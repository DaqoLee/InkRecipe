#include <string.h>
#include <time.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "cJSON.h"

#include "llm_client.h"
#include "app_cfg.h"
#include "geo_loc.h"

static const char *TAG = "llm";

#define HISTORY_ROUNDS   3
#define HISTORY_ITEM_LEN 400
#define RESP_MAX         (8 * 1024)

static char s_history[HISTORY_ROUNDS][2][HISTORY_ITEM_LEN];
static int s_history_count = 0;

/* HTTP 接收缓冲 */
typedef struct {
    char *buf;
    int len;
    int cap;
} resp_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    resp_buf_t *rb = (resp_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rb) {
        if (rb->len + evt->data_len < rb->cap) {
            memcpy(rb->buf + rb->len, evt->data, evt->data_len);
            rb->len += evt->data_len;
            rb->buf[rb->len] = '\0';
        } else {
            ESP_LOGW(TAG, "响应超出缓冲，已截断");
        }
    }
    return ESP_OK;
}

void llm_reset_history(void)
{
    s_history_count = 0;
}

/* 净化 UTF-8：strlcpy 按字节截断可能把多字节汉字切一半，
 * 半个字符进请求体会让服务端判"body invalid"返回400。
 * 这里把尾部不完整的 UTF-8 序列截掉。 */
static void utf8_clean_trunc(char *s)
{
    size_t len = strlen(s);
    if (len == 0) return;
    /* 从尾往前找最后一个 ASCII 或 UTF-8 首字节 */
    size_t i = len;
    while (i > 0 && ((unsigned char)s[i-1] & 0xC0) == 0x80) {
        i--;   /* 跳过续字节 */
    }
    if (i == 0) { s[0] = '\0'; return; }
    size_t lead = i - 1;
    unsigned char c = (unsigned char)s[lead];
    int need = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
    if ((int)(len - lead) < need) {
        s[lead] = '\0';   /* 尾部序列不完整：截掉 */
    }
}

static void push_history(const char *user, const char *assistant)
{
    if (s_history_count < HISTORY_ROUNDS) {
        strlcpy(s_history[s_history_count][0], user, HISTORY_ITEM_LEN);
        strlcpy(s_history[s_history_count][1], assistant, HISTORY_ITEM_LEN);
        utf8_clean_trunc(s_history[s_history_count][0]);
        utf8_clean_trunc(s_history[s_history_count][1]);
        s_history_count++;
    } else {
        /* 满了就整体前移，丢弃最早一轮 */
        for (int i = 1; i < HISTORY_ROUNDS; i++) {
            memcpy(s_history[i - 1][0], s_history[i][0], HISTORY_ITEM_LEN);
            memcpy(s_history[i - 1][1], s_history[i][1], HISTORY_ITEM_LEN);
        }
        strlcpy(s_history[HISTORY_ROUNDS - 1][0], user, HISTORY_ITEM_LEN);
        strlcpy(s_history[HISTORY_ROUNDS - 1][1], assistant, HISTORY_ITEM_LEN);
        utf8_clean_trunc(s_history[HISTORY_ROUNDS - 1][0]);
        utf8_clean_trunc(s_history[HISTORY_ROUNDS - 1][1]);
    }
}

esp_err_t llm_chat(const char *user_text, char *reply, size_t reply_size)
{
    if (!user_text || !reply || reply_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    reply[0] = '\0';

    /* 组装请求体 */
    const app_cfg_t *ac = cfg_get();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", ac->llm_model);

    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");

    /* 角色设定 + 长期记忆合成 system prompt */
    char sysbuf[CFG_PERSONA_MAX + CFG_MEMORY_MAX + 384];
    const char *persona = ac->persona[0] ? ac->persona : cfg_default_persona();
    /* 设备已用 SNTP 校时，把当前日期时间告诉模型，日期类问题不再瞎猜 */
    char nowstr[160] = "";
    time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        localtime_r(&now, &tm);
        static const char *wd[] = {"日","一","二","三","四","五","六"};
        snprintf(nowstr, sizeof(nowstr),
                 "\n\n当前日期时间：%d年%d月%d日 星期%.3s %02d:%02d（东八区）。涉及日期/时间的问题以此为准。",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, wd[tm.tm_wday],
                 tm.tm_hour, tm.tm_min);
    }
    /* IP 定位城市：天气/本地问答以此为准，不再默认北京 */
    char locstr[96] = "";
    const char *city = geo_loc_city();
    if (city && city[0]) {
        snprintf(locstr, sizeof(locstr),
                 "\n\n设备当前定位城市：%s。涉及天气、本地生活的问题以此城市为准。", city);
    }
    if (ac->memory[0]) {
        snprintf(sysbuf, sizeof(sysbuf),
                 "%s%s%s\n\n以下是你已知的关于用户的长期信息，回答时自然参考，不要主动复述：\n%s",
                 persona, nowstr, locstr, ac->memory);
    } else {
        snprintf(sysbuf, sizeof(sysbuf), "%s%s%s", persona, nowstr, locstr);
    }
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", sysbuf);
    cJSON_AddItemToArray(msgs, sys);

    for (int i = 0; i < s_history_count; i++) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "role", "user");
        cJSON_AddStringToObject(u, "content", s_history[i][0]);
        cJSON_AddItemToArray(msgs, u);

        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "role", "assistant");
        cJSON_AddStringToObject(a, "content", s_history[i][1]);
        cJSON_AddItemToArray(msgs, a);
    }

    cJSON *cur = cJSON_CreateObject();
    cJSON_AddStringToObject(cur, "role", "user");
    cJSON_AddStringToObject(cur, "content", user_text);
    cJSON_AddItemToArray(msgs, cur);

    cJSON_AddNumberToObject(root, "max_tokens", 400);
    cJSON_AddNumberToObject(root, "temperature", 0.7);
    /* 联网搜索：回答天气/新闻等实时问题 */
    cJSON_AddBoolToObject(root, "enable_search", true);

    char *body0 = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body0) {
        return ESP_ERR_NO_MEM;
    }
    /* 请求体显式放内部 RAM：cJSON 默认分配可能落 PSRAM，
     * HTTP 发送读 PSRAM 缓冲曾导致服务端收到坏 body 返回 400。 */
    size_t blen = strlen(body0);
    char *body = heap_caps_malloc(blen + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!body) {
        body = body0;
    } else {
        memcpy(body, body0, blen + 1);
        cJSON_free(body0);
    }

    char *resp = heap_caps_malloc(RESP_MAX, MALLOC_CAP_SPIRAM);
    if (!resp) {
        heap_caps_free(body);
        return ESP_ERR_NO_MEM;
    }
    resp[0] = '\0';
    resp_buf_t rb = { .buf = resp, .len = 0, .cap = RESP_MAX };

    char auth[200];
    snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_ASSISTANT_API_KEY);

    esp_http_client_config_t cfg = {
        .url = CONFIG_ASSISTANT_LLM_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .event_handler = http_event_handler,
        .user_data = &rb,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(resp);
        heap_caps_free(body);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth);
    /* 发送前自检：本地解析失败=生成阶段已损坏；并校验无非法控制字符 */
    size_t body_len = strlen(body);
    cJSON *chk = cJSON_Parse(body);
    if (!chk) {
        ESP_LOGE(TAG, "body本地解析失败(%u字节)，前200: %.200s", (unsigned)body_len, body);
    } else {
        cJSON_Delete(chk);
    }
    int bad_ctrl = 0;
    for (size_t k = 0; k < body_len; k++) {
        unsigned char ch = (unsigned char)body[k];
        if (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') { bad_ctrl++; }
    }
    ESP_LOGI(TAG, "chat请求 %u字节 ctrl异常=%d", (unsigned)body_len, bad_ctrl);
    esp_http_client_set_post_field(client, body, body_len);

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "请求失败: %s", esp_err_to_name(err));
        heap_caps_free(body);
        free(resp);
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "接口返回 %d: %s", status, resp);
        /* 打印实际发送的请求体（截断），定位 400 坏体根因 */
        ESP_LOGE(TAG, "发送body(%u字节): %.900s", (unsigned)strlen(body), body);
        heap_caps_free(body);
        free(resp);
        return ESP_FAIL;
    }
    heap_caps_free(body);

    esp_err_t ret = ESP_FAIL;
    cJSON *root2 = cJSON_Parse(resp);
    if (root2) {
        cJSON *choices = cJSON_GetObjectItem(root2, "choices");
        cJSON *first = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
        cJSON *message = first ? cJSON_GetObjectItem(first, "message") : NULL;
        cJSON *content = message ? cJSON_GetObjectItem(message, "content") : NULL;
        if (cJSON_IsString(content)) {
            strlcpy(reply, content->valuestring, reply_size);
            utf8_clean_trunc(reply);
            ESP_LOGI(TAG, "回复: %s", reply);
            push_history(user_text, reply);
            ret = ESP_OK;
        } else {
            ESP_LOGE(TAG, "响应格式异常: %s", resp);
        }
        cJSON_Delete(root2);
    } else {
        ESP_LOGE(TAG, "响应解析失败: %s", resp);
    }

    free(resp);
    return ret;
}
int llm_history_count(void)
{
    return s_history_count;
}

bool llm_history_get(int idx, char *user, size_t user_cap, char *assistant, size_t asst_cap)
{
    if (idx < 0 || idx >= s_history_count) {
        return false;
    }
    if (user && user_cap) {
        strlcpy(user, s_history[idx][0], user_cap);
    }
    if (assistant && asst_cap) {
        strlcpy(assistant, s_history[idx][1], asst_cap);
    }
    return true;
}

esp_err_t llm_generate(const char *system_prompt, const char *user_text,
                       char *out, size_t out_size, int max_tokens)
{
    if (!out || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    out[0] = '\0';

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", cfg_get()->llm_model);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", system_prompt ? system_prompt : "");
    cJSON_AddItemToArray(msgs, sys);
    cJSON *usr = cJSON_CreateObject();
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", user_text ? user_text : "");
    cJSON_AddItemToArray(msgs, usr);
    cJSON_AddNumberToObject(root, "max_tokens", max_tokens);
    cJSON_AddNumberToObject(root, "temperature", 0.8);

    char *body0 = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body0) {
        return ESP_ERR_NO_MEM;
    }
    /* 请求体显式放内部 RAM：cJSON 默认分配可能落 PSRAM，
     * HTTP 发送读 PSRAM 缓冲曾导致服务端收到坏 body 返回 400。 */
    size_t blen = strlen(body0);
    char *body = heap_caps_malloc(blen + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!body) {
        body = body0;
    } else {
        memcpy(body, body0, blen + 1);
        cJSON_free(body0);
    }

    char *resp = heap_caps_malloc(RESP_MAX, MALLOC_CAP_SPIRAM);
    if (!resp) {
        heap_caps_free(body);
        return ESP_ERR_NO_MEM;
    }
    resp[0] = '\0';
    resp_buf_t rb = { .buf = resp, .len = 0, .cap = RESP_MAX };

    char auth[200];
    snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_ASSISTANT_API_KEY);
    esp_http_client_config_t cfg = {
        .url = CONFIG_ASSISTANT_LLM_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .event_handler = http_event_handler,
        .user_data = &rb,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(resp);
        heap_caps_free(body);
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_post_field(client, body, strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    heap_caps_free(body);

    esp_err_t ret = ESP_FAIL;
    if (err == ESP_OK && status == 200) {
        cJSON *r2 = cJSON_Parse(resp);
        if (r2) {
            cJSON *ch = cJSON_GetObjectItem(r2, "choices");
            cJSON *f = cJSON_IsArray(ch) ? cJSON_GetArrayItem(ch, 0) : NULL;
            cJSON *m = f ? cJSON_GetObjectItem(f, "message") : NULL;
            cJSON *c = m ? cJSON_GetObjectItem(m, "content") : NULL;
            if (cJSON_IsString(c)) {
                strlcpy(out, c->valuestring, out_size);
                ret = ESP_OK;
            }
            cJSON_Delete(r2);
        }
    } else {
        ESP_LOGW(TAG, "generate 请求失败 err=%s status=%d", esp_err_to_name(err), status);
    }
    free(resp);
    return ret;
}
