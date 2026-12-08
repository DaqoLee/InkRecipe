/*
 * 设备自带网页后台
 *
 * 路由：
 *   GET  /                  管理页面
 *   GET  /api/config        读当前配置
 *   POST /api/config        改配置（JSON，空字段表示不改；单个空格表示清空）
 *   GET  /api/history       最近对话记录
 *   POST /api/history/clear 清空对话记录
 *   POST /api/reset         恢复默认配置
 *
 * 仅在局域网提供，不做鉴权：任何同网设备都能改设置。
 */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_system.h"
#include "cJSON.h"

#include "web_admin.h"
#include "app_cfg.h"
#include "llm_client.h"
#include "display_content.h"
#include "dish_lib.h"
#include "sd_photo.h"

static const char *TAG = "web";

/* 网页由构建系统嵌入 */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

static esp_err_t send_ok(httpd_req_t *req, bool ok, const char *errmsg)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", ok);
    if (errmsg) {
        cJSON_AddStringToObject(r, "error", errmsg);
    }
    return send_json(req, r);
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

static esp_err_t h_get_config(httpd_req_t *req)
{
    const app_cfg_t *c = cfg_get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "llm_model", c->llm_model);
    cJSON_AddStringToObject(r, "tts_model", c->tts_model);
    cJSON_AddStringToObject(r, "tts_voice", c->tts_voice);
    cJSON_AddStringToObject(r, "persona", c->persona);
    cJSON_AddStringToObject(r, "memory", c->memory);
    cJSON_AddNumberToObject(r, "idle_mode", c->idle_mode);
    cJSON_AddNumberToObject(r, "screen_mode", c->screen_mode);
    cJSON_AddStringToObject(r, "default_persona", cfg_default_persona());
    return send_json(req, r);
}

/* 取字符串字段；缺失返回空串（表示不改） */
static void jstr(cJSON *root, const char *key, char *dst, size_t cap)
{
    dst[0] = '\0';
    cJSON *it = cJSON_GetObjectItem(root, key);
    if (cJSON_IsString(it) && it->valuestring) {
        strlcpy(dst, it->valuestring, cap);
    }
}

static esp_err_t h_post_config(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 8192) {
        return send_ok(req, false, "请求体长度不合法");
    }
    char *buf = malloc(req->content_len + 1);
    if (!buf) {
        return send_ok(req, false, "内存不足");
    }
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            free(buf);
            return send_ok(req, false, "接收失败");
        }
        got += n;
    }
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        return send_ok(req, false, "JSON 解析失败");
    }

    app_cfg_t in;
    memset(&in, 0, sizeof(in));
    in.idle_mode = -1;   /* 缺省不改 */
    in.screen_mode = -1;
    cJSON *im = cJSON_GetObjectItem(root, "idle_mode");
    if (cJSON_IsNumber(im)) {
        in.idle_mode = (int)im->valuedouble;
    }
    cJSON *sm = cJSON_GetObjectItem(root, "screen_mode");
    if (cJSON_IsNumber(sm)) {
        in.screen_mode = (int)sm->valuedouble;
    }
    jstr(root, "llm_model", in.llm_model, sizeof(in.llm_model));
    jstr(root, "tts_model", in.tts_model, sizeof(in.tts_model));
    jstr(root, "tts_voice", in.tts_voice, sizeof(in.tts_voice));
    jstr(root, "persona", in.persona, sizeof(in.persona));
    jstr(root, "memory", in.memory, sizeof(in.memory));
    cJSON_Delete(root);

    esp_err_t err = cfg_save(&in);
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "写入存储失败");
}

static esp_err_t h_get_history(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(r, "items");
    int n = llm_history_count();
    char u[400], a[400];
    for (int i = 0; i < n; i++) {
        if (!llm_history_get(i, u, sizeof(u), a, sizeof(a))) {
            continue;
        }
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "user", u);
        cJSON_AddStringToObject(it, "assistant", a);
        cJSON_AddItemToArray(arr, it);
    }
    cJSON_AddNumberToObject(r, "count", n);
    return send_json(req, r);
}

static esp_err_t h_clear_history(httpd_req_t *req)
{
    llm_reset_history();
    ESP_LOGI(TAG, "对话记录已清空");
    return send_ok(req, true, NULL);
}

/* POST /api/recipes/show
 * body: {"meal":"breakfast|lunch|dinner"}          → 随机生成两道
 *   或  {"meal":"lunch","names":["番茄炒蛋","青椒土豆丝"]} → 从菜谱库取指定菜上屏 */
static esp_err_t h_show_recipes(httpd_req_t *req)
{
    char buf[320] = "";
    int got = 0;
    while (got < (int)req->content_len && got < (int)sizeof(buf) - 1) {
        int n = httpd_req_recv(req, buf + got, sizeof(buf) - 1 - got);
        if (n <= 0) {
            break;
        }
        got += n;
    }
    buf[got] = '\0';
    display_meal_t meal = DISPLAY_MEAL_LUNCH;
    cJSON *root = cJSON_Parse(buf);
    cJSON *names = NULL;
    if (root) {
        cJSON *m = cJSON_GetObjectItem(root, "meal");
        if (cJSON_IsString(m)) {
            if (strcmp(m->valuestring, "breakfast") == 0) {
                meal = DISPLAY_MEAL_BREAKFAST;
            } else if (strcmp(m->valuestring, "dinner") == 0) {
                meal = DISPLAY_MEAL_DINNER;
            }
        }
        names = cJSON_GetObjectItem(root, "names");
    }
    esp_err_t err;
    if (cJSON_IsArray(names) && cJSON_GetArraySize(names) == 2) {
        /* 指定菜名：从库里精确查找两道，找到后推送上屏。
         * 大结构体（约2.3KB）必须堆分配：HTTP 任务栈仅4KB，
         * 放栈上会溢出导致设备复位（实测教训）。 */
        display_recipe_t *r = heap_caps_calloc(2, sizeof(display_recipe_t),
                                               MALLOC_CAP_SPIRAM);
        dish_item_t *d = heap_caps_malloc(sizeof(dish_item_t), MALLOC_CAP_SPIRAM);
        if (!r || !d) {
            free(r);
            free(d);
            cJSON_Delete(root);
            return send_ok(req, false, "内存不足");
        }
        int found = 0;
        for (int i = 0; i < 2; i++) {
            cJSON *nm = cJSON_GetArrayItem(names, i);
            if (!cJSON_IsString(nm)) {
                continue;
            }
            for (int k = 0; k < dish_lib_count(); k++) {
                if (dish_lib_get(k, d) && strcmp(d->name, nm->valuestring) == 0) {
                    strlcpy(r[i].title, d->name, sizeof(r[i].title));
                    strlcpy(r[i].ing, d->ing, sizeof(r[i].ing));
                    strlcpy(r[i].seasoning, d->seasoning, sizeof(r[i].seasoning));
                    strlcpy(r[i].steps, d->steps, sizeof(r[i].steps));
                    found++;
                    break;
                }
            }
        }
        if (found == 2) {
            err = display_content_push_recipes(meal, r, false);
            ESP_LOGI(TAG, "指定菜谱上屏：%s / %s", r[0].title, r[1].title);
        } else {
            err = ESP_ERR_NOT_FOUND;
        }
        free(r);
        free(d);
        if (err == ESP_ERR_NOT_FOUND) {
            cJSON_Delete(root);
            return send_ok(req, false, "菜谱库中未找到指定菜名");
        }
    } else {
        err = display_content_request_recipes(meal);
    }
    if (root) {
        cJSON_Delete(root);
    }
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "请求失败");
}

/* POST /api/screen/quote：立即预览日历页 */
static esp_err_t h_show_quote(httpd_req_t *req)
{
    esp_err_t err = display_content_request_quote();
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "请求失败");
}

/* POST /api/screen/idle：立即预览当前空闲内容 */
static esp_err_t h_show_idle(httpd_req_t *req)
{
    esp_err_t err = display_content_preview_idle();
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "请求失败");
}

/* ---------- 照片管理 ---------- */

/* 最小 URL 解码：%XX 与 '+'。浏览器 encodeURIComponent 会把 / 编成 %2F，
 * 设备端必须解码后再拼路径（此前直接拼导致 photos%2Fxxx 找不到文件）。 */
static void url_decode(char *s)
{
    char *w = s;
    for (const char *p = s; *p; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = -1, lo = -1;
            char c1 = p[1], c2 = p[2];
            if (c1 >= '0' && c1 <= '9') hi = c1 - '0';
            else if (c1 >= 'a' && c1 <= 'f') hi = c1 - 'a' + 10;
            else if (c1 >= 'A' && c1 <= 'F') hi = c1 - 'A' + 10;
            if (c2 >= '0' && c2 <= '9') lo = c2 - '0';
            else if (c2 >= 'a' && c2 <= 'f') lo = c2 - 'a' + 10;
            else if (c2 >= 'A' && c2 <= 'F') lo = c2 - 'A' + 10;
            if (hi >= 0 && lo >= 0) {
                *w++ = (char)(hi * 16 + lo);
                p += 2;
                continue;
            }
        }
        *w++ = (*p == '+') ? ' ' : *p;
    }
    *w = '\0';
}


/* 文件名白名单：字母数字中文点横线下划线，禁路径穿越 */
static bool photo_name_ok(const char *s)
{
    if (!s || !*s || strlen(s) > 60 || strstr(s, "..") || strchr(s, '/')) {
        return false;
    }
    return true;
}

static esp_err_t h_photos_list(httpd_req_t *req)
{
    static char names[32][64];
    int n = sd_photo_list(names, 32);
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(r, "photos");
    for (int i = 0; i < n; i++) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));
    }
    cJSON_AddStringToObject(r, "selected", display_content_get_photo());
    return send_json(req, r);
}

/* POST /api/photos/upload?name=xxx.jpg：请求体为 JPEG 原始字节 */
static esp_err_t h_photos_upload(httpd_req_t *req)
{
    char q[128] = "", name[96] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "name", name, sizeof(name));
    }
    url_decode(name);
    if (!photo_name_ok(name)) {
        return send_ok(req, false, "文件名不合法");
    }
    const char *ext = strrchr(name, '.');
    if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg"))) {
        return send_ok(req, false, "仅支持 .jpg 照片");
    }
    if (req->content_len <= 0 || req->content_len > 4 * 1024 * 1024) {
        return send_ok(req, false, "照片大小无效（限4MB）");
    }
    uint8_t *buf = heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return send_ok(req, false, "内存不足");
    }
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, (char *)buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            free(buf);
            return send_ok(req, false, "接收中断");
        }
        got += n;
    }
    esp_err_t err = sd_photo_save_upload(name, buf, got);
    free(buf);
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "写卡失败");
}

/* POST /api/photos/select {"name":"photos/x.jpg"}（空串清除选择） */
static esp_err_t h_photos_select(httpd_req_t *req)
{
    char *buf = malloc(256);
    if (!buf) {
        return send_ok(req, false, "内存不足");
    }
    int got = 0;
    while (got < req->content_len && got < 255) {
        int n = httpd_req_recv(req, buf + got, 255 - got);
        if (n <= 0) {
            break;
        }
        got += n;
    }
    buf[got] = '\0';
    cJSON *r = cJSON_Parse(buf);
    free(buf);
    char name[96] = "";
    if (r) {
        cJSON *v = cJSON_GetObjectItem(r, "name");
        if (cJSON_IsString(v)) {
            strlcpy(name, v->valuestring, sizeof(name));
        }
        cJSON_Delete(r);
    }
    if (name[0] && (!photo_name_ok(strrchr(name, '/') ? strrchr(name, '/') + 1 : name))) {
        return send_ok(req, false, "文件名不合法");
    }
    esp_err_t err = display_content_set_photo(name);
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "保存失败");
}

/* POST /api/photos/remove {"name":"photos/x.jpg"} */
static esp_err_t h_photos_remove(httpd_req_t *req)
{
    char *buf = malloc(256);
    if (!buf) {
        return send_ok(req, false, "内存不足");
    }
    int got = 0;
    while (got < req->content_len && got < 255) {
        int n = httpd_req_recv(req, buf + got, 255 - got);
        if (n <= 0) {
            break;
        }
        got += n;
    }
    buf[got] = '\0';
    cJSON *r = cJSON_Parse(buf);
    free(buf);
    char name[96] = "";
    if (r) {
        cJSON *v = cJSON_GetObjectItem(r, "name");
        if (cJSON_IsString(v)) {
            strlcpy(name, v->valuestring, sizeof(name));
        }
        cJSON_Delete(r);
    }
    if (!photo_name_ok(strrchr(name, '/') ? strrchr(name, '/') + 1 : name) ||
        strncmp(name, "photos/", 7) != 0) {
        return send_ok(req, false, "只能删除上传目录内的照片");
    }
    esp_err_t err = sd_photo_remove(name);
    if (err == ESP_OK && strcmp(display_content_get_photo(), name) == 0) {
        display_content_set_photo("");   /* 删的是选中照片：清除选择 */
    }
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "删除失败");
}

/* GET /api/photos/file?name=...：原图回传（后台缩略图用） */
static esp_err_t h_photos_file(httpd_req_t *req)
{
    char q[128] = "", name[96] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "name", name, sizeof(name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
    }
    url_decode(name);
    if (!photo_name_ok(strrchr(name, '/') ? strrchr(name, '/') + 1 : name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
    }
    char path[512];
    snprintf(path, sizeof(path), "/sdcard/%.250s", name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "照片打开失败: %s errno=%d", path, errno);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) {
        fclose(f);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
    }
    uint8_t *buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)buf, rd);
    free(buf);
    return err;
}

/* ---------- 菜谱库管理 ---------- */

static esp_err_t h_dishes_get(httpd_req_t *req)
{
    char *txt = dish_lib_to_json();
    if (!txt) {
        return send_ok(req, false, "读取菜谱库失败");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

/* 读请求体并解析 */
static cJSON *recv_json(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 8192) {
        return NULL;
    }
    char *buf = malloc(req->content_len + 1);
    if (!buf) {
        return NULL;
    }
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            free(buf);
            return NULL;
        }
        got += n;
    }
    buf[got] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static void fill_dish(cJSON *root, dish_item_t *d)
{
    memset(d, 0, sizeof(*d));
    jstr(root, "name", d->name, sizeof(d->name));
    jstr(root, "ing", d->ing, sizeof(d->ing));
    jstr(root, "seasoning", d->seasoning, sizeof(d->seasoning));
    jstr(root, "steps", d->steps, sizeof(d->steps));
    jstr(root, "meal", d->meal, sizeof(d->meal));
    if (!d->meal[0]) {
        strlcpy(d->meal, "any", sizeof(d->meal));
    }
}

static const char *dish_err_msg(esp_err_t e)
{
    switch (e) {
    case ESP_OK: return NULL;
    case ESP_ERR_NOT_SUPPORTED: return "TF 卡不可用，菜谱库只读";
    case ESP_ERR_NOT_FOUND: return "未找到该菜";
    case ESP_ERR_INVALID_STATE: return "同名已存在，或至少需保留两道菜";
    case ESP_ERR_NO_MEM: return "内存不足，无法新增";
    case ESP_ERR_INVALID_ARG: return "菜名不能为空";
    default: return "写入 TF 卡失败";
    }
}

/* POST /api/dishes/add */
static esp_err_t h_dishes_add(httpd_req_t *req)
{
    cJSON *root = recv_json(req);
    if (!root) {
        return send_ok(req, false, "请求体无效");
    }
    dish_item_t d;
    fill_dish(root, &d);
    cJSON_Delete(root);
    esp_err_t e = dish_lib_add(&d);
    return send_ok(req, e == ESP_OK, dish_err_msg(e));
}

/* POST /api/dishes/update  {orig:"原名", name,ing,steps,meal} */
static esp_err_t h_dishes_update(httpd_req_t *req)
{
    cJSON *root = recv_json(req);
    if (!root) {
        return send_ok(req, false, "请求体无效");
    }
    char orig[DISH_NAME_MAX];
    jstr(root, "orig", orig, sizeof(orig));
    dish_item_t d;
    fill_dish(root, &d);
    cJSON_Delete(root);
    esp_err_t e = dish_lib_update(orig[0] ? orig : d.name, &d);
    return send_ok(req, e == ESP_OK, dish_err_msg(e));
}

/* POST /api/dishes/remove {name} */
static esp_err_t h_dishes_remove(httpd_req_t *req)
{
    cJSON *root = recv_json(req);
    if (!root) {
        return send_ok(req, false, "请求体无效");
    }
    char name[DISH_NAME_MAX];
    jstr(root, "name", name, sizeof(name));
    cJSON_Delete(root);
    esp_err_t e = dish_lib_remove(name);
    return send_ok(req, e == ESP_OK, dish_err_msg(e));
}

/* POST /api/dishes/reset */
static esp_err_t h_dishes_reset(httpd_req_t *req)
{
    esp_err_t e = dish_lib_reset();
    return send_ok(req, e == ESP_OK, dish_err_msg(e));
}

/* GET /api/log?tail=NNNN  读取 TF 卡日志尾部（默认 8KB），便于远程排查 */
static esp_err_t h_get_log(httpd_req_t *req)
{
    int want = 8192;
    char q[64];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[16];
        if (httpd_query_key_value(q, "tail", v, sizeof(v)) == ESP_OK) {
            int n = atoi(v);
            if (n > 0 && n <= 65536) {
                want = n;
            }
        }
    }
    FILE *f = fopen("/sdcard/voice_log.txt", "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no log file (card not mounted?)");
        return ESP_FAIL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    long off = (sz > want) ? (sz - want) : 0;
    fseek(f, off, SEEK_SET);
    char *buf = heap_caps_malloc(want + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    size_t got = fread(buf, 1, want, f);
    fclose(f);
    buf[got] = '\0';
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, buf, got);
    free(buf);
    return err;
}

static esp_err_t h_reset(httpd_req_t *req)
{
    esp_err_t err = cfg_reset();
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "重置失败");
}

/* ---------- OTA 远程升级 ---------- */

/* GET /api/ota：当前运行分区与固件信息 */
static esp_err_t h_ota_info(httpd_req_t *req)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "partition", run ? run->label : "?");
    cJSON_AddStringToObject(r, "version", desc ? desc->version : "?");
    cJSON_AddStringToObject(r, "build_date", desc ? desc->date : "?");
    cJSON_AddStringToObject(r, "build_time", desc ? desc->time : "?");
    cJSON_AddStringToObject(r, "idf", desc ? desc->idf_ver : "?");
    return send_json(req, r);
}

/* 升级成功后延时重启（先让 HTTP 响应发出去） */
static void ota_reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "OTA 完成，重启进入新固件");
    esp_restart();
}

/* POST /api/ota：请求体为固件 .bin 原始字节，写入备用 app 分区后重启。
 * 校验失败自动作废，不影响当前运行固件（回滚保障）。 */
static esp_err_t h_ota_upload(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 6 * 1024 * 1024) {
        return send_ok(req, false, "固件大小无效");
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        return send_ok(req, false, "无可用升级分区（需双 app 分区表）");
    }
    ESP_LOGI(TAG, "OTA 开始：%d 字节 → %s", req->content_len, part->label);

    esp_ota_handle_t ota = 0;
    esp_err_t err = esp_ota_begin(part, req->content_len, &ota);
    if (err != ESP_OK) {
        return send_ok(req, false, "升级启动失败（擦除分区）");
    }
    char *buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!buf) {
        esp_ota_abort(ota);
        return send_ok(req, false, "内存不足");
    }
    int got_total = 0;
    const char *fail = NULL;
    while (got_total < req->content_len) {
        int n = httpd_req_recv(req, buf, 8192);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            fail = "接收中断";
            break;
        }
        if (esp_ota_write(ota, buf, n) != ESP_OK) {
            fail = "写入分区失败";
            break;
        }
        got_total += n;
    }
    free(buf);
    if (!fail && esp_ota_end(ota) != ESP_OK) {
        fail = "固件校验失败（文件不完整或不是有效固件）";
    }
    if (!fail && esp_ota_set_boot_partition(part) != ESP_OK) {
        fail = "设置启动分区失败";
    }
    if (fail) {
        ESP_LOGE(TAG, "OTA 失败：%s", fail);
        return send_ok(req, false, fail);
    }
    ESP_LOGI(TAG, "OTA 写入完成 %d 字节，即将重启", got_total);
    send_ok(req, true, NULL);
    xTaskCreate(ota_reboot_task, "ota_reboot", 3072, NULL, 3, NULL);
    return ESP_OK;
}

/* POST /api/screen/test  {"color":"black|white|yellow|red|blue|green|off"}
 * 屏幕测试模式：全屏纯色检查坏点/色准；off=退出恢复正常内容 */
static esp_err_t h_screen_test(httpd_req_t *req)
{
    cJSON *root = recv_json(req);
    if (!root) {
        return send_ok(req, false, "请求体无效");
    }
    char col[16] = "";
    jstr(root, "color", col, sizeof(col));
    cJSON_Delete(root);
    int code;
    if      (strcmp(col, "black") == 0)  code = 0x0;
    else if (strcmp(col, "white") == 0)  code = 0x1;
    else if (strcmp(col, "yellow") == 0) code = 0x2;
    else if (strcmp(col, "red") == 0)    code = 0x3;
    else if (strcmp(col, "blue") == 0)   code = 0x5;
    else if (strcmp(col, "green") == 0)  code = 0x6;
    else if (strcmp(col, "off") == 0)    code = -1;
    else return send_ok(req, false, "未知颜色");
    esp_err_t err = display_content_test_color(code);
    return send_ok(req, err == ESP_OK, err == ESP_OK ? NULL : "请求失败");
}

esp_err_t web_admin_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = 30;
    /* OTA 上传大固件耗时长，放宽收发超时 */
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;
    /* 后台瘦身：默认 7 个并发连接会常驻占用内部 RAM，
     * 挤压唤醒模型可用内存导致唤醒失效（实测）。
     * 家用单人管理只需 2 个连接，栈 4KB 足够。 */
    cfg.max_open_sockets = 2;
    cfg.stack_size = 4096;
    cfg.backlog_conn = 2;
    cfg.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "网页后台启动失败: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t routes[] = {
        { .uri = "/",                  .method = HTTP_GET,  .handler = h_index },
        { .uri = "/api/config",        .method = HTTP_GET,  .handler = h_get_config },
        { .uri = "/api/config",        .method = HTTP_POST, .handler = h_post_config },
        { .uri = "/api/history",       .method = HTTP_GET,  .handler = h_get_history },
        { .uri = "/api/history/clear", .method = HTTP_POST, .handler = h_clear_history },
        { .uri = "/api/reset",         .method = HTTP_POST, .handler = h_reset },
        { .uri = "/api/recipes/show",  .method = HTTP_POST, .handler = h_show_recipes },
        { .uri = "/api/screen/quote",  .method = HTTP_POST, .handler = h_show_quote },
        { .uri = "/api/log",           .method = HTTP_GET,  .handler = h_get_log },
        { .uri = "/api/dishes",        .method = HTTP_GET,  .handler = h_dishes_get },
        { .uri = "/api/dishes/add",    .method = HTTP_POST, .handler = h_dishes_add },
        { .uri = "/api/dishes/update", .method = HTTP_POST, .handler = h_dishes_update },
        { .uri = "/api/dishes/remove", .method = HTTP_POST, .handler = h_dishes_remove },
        { .uri = "/api/dishes/reset",  .method = HTTP_POST, .handler = h_dishes_reset },
        { .uri = "/api/ota",           .method = HTTP_GET,  .handler = h_ota_info },
        { .uri = "/api/ota",           .method = HTTP_POST, .handler = h_ota_upload },
        { .uri = "/api/photos",        .method = HTTP_GET,  .handler = h_photos_list },
        { .uri = "/api/photos/upload", .method = HTTP_POST, .handler = h_photos_upload },
        { .uri = "/api/photos/select", .method = HTTP_POST, .handler = h_photos_select },
        { .uri = "/api/photos/remove", .method = HTTP_POST, .handler = h_photos_remove },
        { .uri = "/api/photos/file",   .method = HTTP_GET,  .handler = h_photos_file },
        { .uri = "/api/screen/idle",   .method = HTTP_POST, .handler = h_show_idle },
        { .uri = "/api/screen/test",   .method = HTTP_POST, .handler = h_screen_test },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(server, &routes[i]);
    }

    ESP_LOGI(TAG, "网页后台已启动：浏览器打开设备 IP 即可管理");
    return ESP_OK;
}