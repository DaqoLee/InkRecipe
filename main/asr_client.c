#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "cJSON.h"

#include "app_config.h"
#include "audio_board.h"
#include "asr_client.h"

static const char *TAG = "asr";

#define BIT_WS_CONNECTED  BIT0
#define BIT_TASK_STARTED  BIT1
#define BIT_TASK_DONE     BIT2
#define BIT_TASK_FAILED   BIT3

#define TEXT_MAX_LEN     768

static esp_websocket_client_handle_t s_client = NULL;
static EventGroupHandle_t s_events = NULL;
static char s_task_id[40];
static char s_text[TEXT_MAX_LEN];
static size_t s_text_len = 0;
static bool s_inited = false;

/* 服务端的一条 JSON 可能被拆成多个 TCP 分片，这里累积成完整消息 */
static char *s_msg_buf;   /* PSRAM */
#define MSG_BUF_CAP (TEXT_MAX_LEN * 4)
static int s_msg_len = 0;

static void handle_server_message(const char *json, int len);

/* 把收到的分片拼起来，凑满一整条再解析 */
static void accumulate_and_handle(const esp_websocket_event_data_t *ev)
{
    if (ev->payload_offset == 0) {
        s_msg_len = 0;
    }
    if (s_msg_len + ev->data_len >= MSG_BUF_CAP) {
        s_msg_len = 0;
        return;
    }
    memcpy(s_msg_buf + s_msg_len, ev->data_ptr, ev->data_len);
    s_msg_len += ev->data_len;

    if (ev->payload_offset + ev->data_len >= ev->payload_len && s_msg_len > 0) {
        s_msg_buf[s_msg_len] = '\0';
        handle_server_message(s_msg_buf, s_msg_len);
        s_msg_len = 0;
    }
}

/* 追加识别到的句子 */
static void append_text(const char *txt)
{
    if (!txt || !txt[0]) {
        return;
    }
    size_t add = strlen(txt);
    if (s_text_len + add + 1 >= sizeof(s_text)) {
        return;
    }
    memcpy(s_text + s_text_len, txt, add);
    s_text_len += add;
    s_text[s_text_len] = '\0';
}

static void handle_server_message(const char *json, int len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        return;
    }
    cJSON *header = cJSON_GetObjectItem(root, "header");
    cJSON *event = header ? cJSON_GetObjectItem(header, "event") : NULL;
    if (!cJSON_IsString(event)) {
        cJSON_Delete(root);
        return;
    }

    const char *ev = event->valuestring;
    if (strcmp(ev, "task-started") == 0) {
        ESP_LOGI(TAG, "识别任务已启动");
        xEventGroupSetBits(s_events, BIT_TASK_STARTED);
    } else if (strcmp(ev, "result-generated") == 0) {
        cJSON *payload = cJSON_GetObjectItem(root, "payload");
        cJSON *output = payload ? cJSON_GetObjectItem(payload, "output") : NULL;
        cJSON *sentence = output ? cJSON_GetObjectItem(output, "sentence") : NULL;
        if (sentence) {
            /* 心跳包没有 sentence，直接跳过 */
            cJSON *text = cJSON_GetObjectItem(sentence, "text");
            cJSON *end = cJSON_GetObjectItem(sentence, "sentence_end");
            if (cJSON_IsString(text) && cJSON_IsTrue(end)) {
                ESP_LOGI(TAG, "识别: %s", text->valuestring);
                append_text(text->valuestring);
            }
        }
    } else if (strcmp(ev, "task-finished") == 0) {
        ESP_LOGI(TAG, "识别任务结束");
        xEventGroupSetBits(s_events, BIT_TASK_DONE);
    } else if (strcmp(ev, "task-failed") == 0) {
        cJSON *code = cJSON_GetObjectItem(header, "error_code");
        cJSON *msg = cJSON_GetObjectItem(header, "error_message");
        ESP_LOGE(TAG, "识别失败: %s / %s",
                 cJSON_IsString(code) ? code->valuestring : "?",
                 cJSON_IsString(msg) ? msg->valuestring : "?");
        xEventGroupSetBits(s_events, BIT_TASK_FAILED);
    }

    cJSON_Delete(root);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WebSocket 已连接");
        xEventGroupSetBits(s_events, BIT_WS_CONNECTED);
        break;

    case WEBSOCKET_EVENT_DATA:
        /* 文本帧是 JSON 事件，二进制帧本次用不到 */
        if (ev->op_code == 0x01 && ev->data_len > 0) {
            accumulate_and_handle(ev);
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WebSocket 断开");
        xEventGroupClearBits(s_events, BIT_WS_CONNECTED);
        break;

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "WebSocket 出错: type=%d, http=%d",
                 ev->error_handle.error_type, ev->error_handle.esp_ws_handshake_status_code);
        xEventGroupSetBits(s_events, BIT_TASK_FAILED);
        break;

    default:
        break;
    }
}

static void make_task_id(void)
    {
    uint32_t a = esp_random();
    uint32_t b = esp_random();
    snprintf(s_task_id, sizeof(s_task_id), "%08" PRIx32 "%08" PRIx32, a, b);
}

static esp_err_t send_json(const char *json)
{
    int n = esp_websocket_client_send_text(s_client, json, strlen(json), pdMS_TO_TICKS(5000));
    if (n < 0) {
        ESP_LOGE(TAG, "发送失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* 建立到识别服务的 WebSocket 连接（内部使用，供预热与开录复用） */
static esp_err_t ensure_connected(void)
{
    if (s_client && esp_websocket_client_is_connected(s_client)) {
        return ESP_OK;
    }

    static char uri[160];
    snprintf(uri, sizeof(uri), "wss://%s/api-ws/v1/inference", CONFIG_ASSISTANT_WS_HOST);

    static char headers[220];
    snprintf(headers, sizeof(headers),
             "Authorization: Bearer %s\r\n", CONFIG_ASSISTANT_API_KEY);

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .buffer_size = 4096,
        .task_stack = 6144,
        .disable_auto_reconnect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .network_timeout_ms = 12000,
    };

    if (s_client) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
    }
    s_client = esp_websocket_client_init(&cfg);
    if (!s_client) {
        ESP_LOGE(TAG, "WebSocket 初始化失败");
        return ESP_FAIL;
    }
    esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);

    esp_err_t err = esp_websocket_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WebSocket 启动失败: %s", esp_err_to_name(err));
        return err;
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_WS_CONNECTED, pdFALSE, pdFALSE,
                                          pdMS_TO_TICKS(12000));
    if (!(bits & BIT_WS_CONNECTED)) {
        ESP_LOGE(TAG, "连接识别服务超时");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* 开机预热：先把 TLS 握手做完，首次按键就不必再等 */
esp_err_t asr_prewarm(void)
{
    if (!s_events) {
        s_events = xEventGroupCreate();
        if (!s_events) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ensure_connected();
}

esp_err_t asr_start(void)
{
    if (!s_msg_buf) {
        s_msg_buf = heap_caps_malloc(MSG_BUF_CAP, MALLOC_CAP_SPIRAM);
        if (!s_msg_buf) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_events) {
        s_events = xEventGroupCreate();
        if (!s_events) {
            return ESP_ERR_NO_MEM;
        }
    }
    xEventGroupClearBits(s_events, 0xFFFF);
    s_text_len = 0;
    s_text[0] = '\0';
    s_msg_len = 0;
    make_task_id();

    esp_err_t err = ESP_OK;
    EventBits_t bits = 0;

    /* 连接复用：服务端允许在一条连接上跑多个任务，
     * 复用可将每次按键的等待从两秒降到几乎为零。 */
    err = ensure_connected();
    if (err != ESP_OK) {
        return err;
    }

    /* 构造 run-task。注意：parameters 必须包含 format/sample_rate，
     * payload.input 必须是空对象，缺了会报 Invalid payload data。 */
    cJSON *root = cJSON_CreateObject();
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    cJSON_AddStringToObject(header, "action", "run-task");
    cJSON_AddStringToObject(header, "task_id", s_task_id);
    cJSON_AddStringToObject(header, "streaming", "duplex");

    cJSON *payload = cJSON_AddObjectToObject(root, "payload");
    cJSON_AddStringToObject(payload, "task_group", "audio");
    cJSON_AddStringToObject(payload, "task", "asr");
    cJSON_AddStringToObject(payload, "function", "recognition");
    cJSON_AddStringToObject(payload, "model", CONFIG_ASSISTANT_ASR_MODEL);
    cJSON_AddObjectToObject(payload, "input");

    cJSON *params = cJSON_AddObjectToObject(payload, "parameters");
    cJSON_AddStringToObject(params, "format", "pcm");
    cJSON_AddNumberToObject(params, "sample_rate", AUDIO_SAMPLE_RATE);
    cJSON *langs = cJSON_AddArrayToObject(params, "language_hints");
    cJSON_AddItemToArray(langs, cJSON_CreateString("zh"));
    cJSON_AddBoolToObject(params, "punctuation_prediction_enabled", true);
    cJSON_AddBoolToObject(params, "inverse_text_normalization_enabled", true);
    cJSON_AddBoolToObject(params, "disfluency_removal_enabled", false);
    /* 服务端 23 秒收不到数据会断开；开启心跳以便长时间静音也不掉线 */
    cJSON_AddBoolToObject(params, "heartbeat", true);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    err = send_json(json);
    cJSON_free(json);
    if (err != ESP_OK) {
        return err;
    }

    bits = xEventGroupWaitBits(s_events, BIT_TASK_STARTED | BIT_TASK_FAILED, pdFALSE, pdFALSE,
                               pdMS_TO_TICKS(8000));
    if (!(bits & BIT_TASK_STARTED)) {
        ESP_LOGE(TAG, "识别任务启动失败（检查 API Key 是否有效、是否已开通该模型）");
        return ESP_FAIL;
    }

    s_inited = true;
    return ESP_OK;
}

esp_err_t asr_feed(const int16_t *pcm, int samples)
{
    if (!s_client || !s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    int bytes = samples * sizeof(int16_t);
    int sent = esp_websocket_client_send_bin(s_client, (const char *)pcm, bytes, pdMS_TO_TICKS(5000));
    if (sent < 0) {
        ESP_LOGW(TAG, "音频发送失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t asr_finish(char *out_text, size_t out_size)
{
    if (!s_client || !s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    cJSON_AddStringToObject(header, "action", "finish-task");
    cJSON_AddStringToObject(header, "task_id", s_task_id);
    cJSON_AddStringToObject(header, "streaming", "duplex");
    cJSON *payload = cJSON_AddObjectToObject(root, "payload");
    cJSON_AddObjectToObject(payload, "input");

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        send_json(json);
        cJSON_free(json);
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_TASK_DONE | BIT_TASK_FAILED, pdFALSE, pdFALSE,
                                          pdMS_TO_TICKS(10000));
    s_inited = false;

    if (bits & BIT_TASK_FAILED) {
        /* 任务失败后连接不可再用 */
        asr_disconnect();
        return ESP_FAIL;
    }
    if (!(bits & BIT_TASK_DONE)) {
        ESP_LOGW(TAG, "等待识别结果超时");
        asr_disconnect();
        return ESP_ERR_TIMEOUT;
    }

    if (out_text && out_size > 0) {
        strlcpy(out_text, s_text, out_size);
    }
    return s_text_len > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

void asr_abort(void)
{
    /* 中途放弃时必须断开连接：一条连接上不能同时跑两个任务，
     * 若只标记结束而不发 finish-task，服务端任务会一直挂着，
     * 导致下一次 run-task 被拒绝。断开后下次会重新握手。 */
    asr_disconnect();
}

/* 彻底断开连接。出错或中断时调用，下次会重新握手 */
void asr_disconnect(void)
{
    s_inited = false;
    if (s_client) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
    }
}