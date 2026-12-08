/*
 * IP 定位（城市级）：查出口 IP 归属城市，供天气/本地问答注入系统提示。
 * 接口 ip-api.com（免费、无需 key、HTTP）。结果缓存 NVS，重启不丢、查询失败用旧值。
 */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "nvs.h"

#include "geo_loc.h"

static const char *TAG = "geo";
#define NVS_NS   "assistant"
#define NVS_KEY  "geo_city"
#define CITY_MAX 48

static char s_city[CITY_MAX] = "";

typedef struct { char *buf; int len; int cap; } rbuf_t;

static esp_err_t on_data(esp_http_client_event_t *evt)
{
    rbuf_t *rb = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rb &&
        rb->len + evt->data_len < rb->cap) {
        memcpy(rb->buf + rb->len, evt->data, evt->data_len);
        rb->len += evt->data_len;
    }
    return ESP_OK;
}

void geo_loc_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_city);
        nvs_get_str(h, NVS_KEY, s_city, &len);
        nvs_close(h);
    }
    if (s_city[0]) {
        ESP_LOGI(TAG, "缓存定位城市：%s", s_city);
    }
}

const char *geo_loc_city(void)
{
    return s_city;
}

esp_err_t geo_loc_refresh(void)
{
    rbuf_t rb = { .buf = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM), .len = 0, .cap = 2048 };
    if (!rb.buf) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_config_t cfg = {
        .url = "http://ip-api.com/json/?lang=zh-CN&fields=status,country,regionName,city",
        .event_handler = on_data,
        .user_data = &rb,
        .timeout_ms = 10000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    esp_err_t err = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);

    esp_err_t ret = ESP_FAIL;
    if (err == ESP_OK && status == 200) {
        rb.buf[rb.len] = '\0';
        cJSON *r = cJSON_Parse(rb.buf);
        if (r) {
            cJSON *st = cJSON_GetObjectItem(r, "status");
            cJSON *city = cJSON_GetObjectItem(r, "city");
            cJSON *region = cJSON_GetObjectItem(r, "regionName");
            if (cJSON_IsString(st) && strcmp(st->valuestring, "success") == 0) {
                /* 优先城市，直辖市等 city 为空时用省/地区 */
                const char *name = NULL;
                if (cJSON_IsString(city) && city->valuestring[0]) {
                    name = city->valuestring;
                } else if (cJSON_IsString(region) && region->valuestring[0]) {
                    name = region->valuestring;
                }
                if (name) {
                    strlcpy(s_city, name, sizeof(s_city));
                    nvs_handle_t h;
                    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                        nvs_set_str(h, NVS_KEY, s_city);
                        nvs_commit(h);
                        nvs_close(h);
                    }
                    ESP_LOGI(TAG, "IP 定位城市：%s", s_city);
                    ret = ESP_OK;
                }
            }
            cJSON_Delete(r);
        }
    }
    free(rb.buf);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "IP 定位失败（err=%s status=%d），沿用缓存：%s",
                 esp_err_to_name(err), status, s_city[0] ? s_city : "无");
    }
    return ret;
}
