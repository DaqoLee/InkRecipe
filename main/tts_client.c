#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "cJSON.h"

#include "app_config.h"
#include "audio_board.h"
#include "tts_client.h"
#include "app_cfg.h"

static const char *TAG = "tts";

#define BIT_WS_CONNECTED  BIT0
#define BIT_TASK_STARTED  BIT1
#define BIT_TASK_DONE     BIT2
#define BIT_TASK_FAILED   BIT3

/* 播放缓冲：约 256KB，可缓存 8 秒 16kHz 音频。
 * 放在 PSRAM 里，避免占用内部 RAM。 */
#define RING_BYTES       (256 * 1024)
#define PLAY_CHUNK_SIZE  1024   /* 每次交给 I2S 的采样点上限 */

static esp_websocket_client_handle_t s_client = NULL;
static EventGroupHandle_t s_events = NULL;
static char s_task_id[40];

/* 播放线程与它的缓冲。音频接收和 I2S 播放解耦，
 * 网络回调不会被播放阻塞，长时间回复也不会把连接拖断。 */
static RingbufHandle_t s_ring = NULL;
static TaskHandle_t s_play_task = NULL;
static SemaphoreHandle_t s_pending_lock = NULL;
static volatile int s_pending_samples = 0;
static volatile bool s_play_quit = false;

/* 重采样状态：把 TTS_SAMPLE_RATE 的声音转成 AUDIO_SAMPLE_RATE */
static double s_rs_pos = 0.0;
static int16_t s_rs_prev = 0;
static bool s_rs_has_prev = false;

/* ---------- 播放线程 ---------- */

static void play_task(void *arg)
{
    int16_t *buf = heap_caps_malloc(PLAY_CHUNK_SIZE * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "播放缓冲分配失败");
        s_play_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    while (true) {   /* 常驻，避免反复申请任务栈 */
        size_t got = 0;
        int16_t *data = (int16_t *)xRingbufferReceiveUpTo(s_ring, &got,
                                                         pdMS_TO_TICKS(100),
                                                         PLAY_CHUNK_SIZE * sizeof(int16_t));
        if (!data || got == 0) {
            continue;
        }
        int samples = (int)(got / sizeof(int16_t));
        memcpy(buf, data, got);
        vRingbufferReturnItem(s_ring, data);

        audio_board_play(buf, samples);

        if (s_pending_lock) {
            xSemaphoreTake(s_pending_lock, portMAX_DELAY);
            s_pending_samples -= samples;
            if (s_pending_samples < 0) {
                s_pending_samples = 0;
            }
            xSemaphoreGive(s_pending_lock);
        }
    }

    free(buf);
    s_play_task = NULL;
    vTaskDelete(NULL);
}

static void playback_start(void)
{
    s_play_quit = false;
    s_pending_samples = 0;

    if (!s_ring) {
        s_ring = xRingbufferCreateWithCaps(RING_BYTES, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
        if (!s_ring) {
            /* PSRAM 不可用时退回内部 RAM，容量减半 */
            s_ring = xRingbufferCreate(64 * 1024, RINGBUF_TYPE_BYTEBUF);
        }
    }
    if (!s_pending_lock) {
        s_pending_lock = xSemaphoreCreateMutex();
    }
    if (s_play_task == NULL) {
        xTaskCreate(play_task, "tts_play", 8192, NULL, 5, &s_play_task);
    }
}

/* 等待缓冲里的音频全部播完 */
static void playback_drain(int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        int pending = 0;
        if (s_pending_lock) {
            xSemaphoreTake(s_pending_lock, portMAX_DELAY);
            pending = s_pending_samples;
            xSemaphoreGive(s_pending_lock);
        }
        if (pending <= 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        waited += 20;
    }
}

static void playback_stop(void)
{
    /* 播放线程常驻不销毁：反复创建/删除 8KB 栈会加剧内部RAM碎片，
     * 导致第二次播报时创建 WebSocket 任务失败（实测）。
     * 这里只清空缓冲，线程继续等待下一次播报。 */
    if (s_ring) {
        size_t got = 0;
        void *p;
        while ((p = xRingbufferReceiveUpTo(s_ring, &got, 0, RING_BYTES)) != NULL) {
            vRingbufferReturnItem(s_ring, p);
        }
    }
    s_pending_samples = 0;
}

/* 把样本压入缓冲。缓冲满时阻塞等待播放腾出空间，形成自然背压 */
static void push_samples(const int16_t *data, int samples)
{
    if (!s_ring || samples <= 0) {
        return;
    }
    size_t bytes = (size_t)samples * sizeof(int16_t);
    if (xRingbufferSend(s_ring, data, bytes, pdMS_TO_TICKS(5000)) == pdTRUE) {
        if (s_pending_lock) {
            xSemaphoreTake(s_pending_lock, portMAX_DELAY);
            s_pending_samples += samples;
            xSemaphoreGive(s_pending_lock);
        }
    } else {
        ESP_LOGW(TAG, "播放缓冲已满，丢弃 %d 个采样", samples);
    }
}

/* ---------- 重采样 ---------- */

static void resampler_reset(void)
{
    s_rs_pos = 0.0;
    s_rs_prev = 0;
    s_rs_has_prev = false;
}

/* 线性插值重采样。把一块 22050Hz 的音频转成 16kHz 后入缓冲 */
static void resample_and_push(const int16_t *in, int count)
{
    if (count <= 0) {
        return;
    }
    const double step = (double)TTS_SAMPLE_RATE / (double)AUDIO_SAMPLE_RATE;

    /* 概念上把本块拼成序列：[-1]=上一块末尾, [0..count-1]=本块 */
    int16_t prev_val = s_rs_has_prev ? s_rs_prev : in[0];
    double pos = s_rs_pos;
    int total = count + 1;   /* 序列长度 */

    static int16_t out[2048];
    int out_n = 0;

    while (true) {
        int idx = (int)pos;
        if (idx >= total - 1) {
            break;
        }
        int16_t s0 = (idx == 0) ? prev_val : in[idx - 1];
        int16_t s1 = in[idx];
        double frac = pos - (double)idx;
        double v = (double)s0 + ((double)s1 - (double)s0) * frac;

        out[out_n++] = (int16_t)v;
        if (out_n >= (int)sizeof(out) / (int)sizeof(out[0])) {
            push_samples(out, out_n);
            out_n = 0;
        }
        pos += step;
    }
    if (out_n > 0) {
        push_samples(out, out_n);
    }

    /* 坐标原点前移到本块末尾，供下一块衔接 */
    s_rs_pos = pos - (double)(total - 1);
    s_rs_prev = in[count - 1];
    s_rs_has_prev = true;
}

/* ---------- WebSocket ---------- */

/* 服务端 JSON 可能被拆成多个分片，累积后再解析 */
static char *s_msg_buf;   /* PSRAM */
#define TTS_MSG_CAP 4096
static int s_msg_len = 0;

static void handle_server_message(const char *json, int len);

static void accumulate_and_handle(const esp_websocket_event_data_t *ev)
{
    if (ev->payload_offset == 0) {
        s_msg_len = 0;
    }
    if (s_msg_len + ev->data_len >= TTS_MSG_CAP) {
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

static void handle_server_message(const char *json, int len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        return;
    }
    cJSON *header = cJSON_GetObjectItem(root, "header");
    cJSON *event = header ? cJSON_GetObjectItem(header, "event") : NULL;
    if (cJSON_IsString(event)) {
        const char *ev = event->valuestring;
        if (strcmp(ev, "task-started") == 0) {
            xEventGroupSetBits(s_events, BIT_TASK_STARTED);
        } else if (strcmp(ev, "task-finished") == 0) {
            xEventGroupSetBits(s_events, BIT_TASK_DONE);
        } else if (strcmp(ev, "task-failed") == 0) {
            cJSON *msg = cJSON_GetObjectItem(header, "error_message");
            ESP_LOGE(TAG, "合成失败: %s", cJSON_IsString(msg) ? msg->valuestring : "?");
            xEventGroupSetBits(s_events, BIT_TASK_FAILED);
        }
    }
    cJSON_Delete(root);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xEventGroupSetBits(s_events, BIT_WS_CONNECTED);
        break;

    case WEBSOCKET_EVENT_DATA:
        if (ev->op_code == 0x02 && ev->data_len > 0) {
            /* 二进制帧 = 裸 PCM，直接重采样入缓冲，由播放线程送出 */
            resample_and_push((const int16_t *)ev->data_ptr, ev->data_len / 2);
        } else if (ev->op_code == 0x01 && ev->data_len > 0) {
            accumulate_and_handle(ev);
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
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

static esp_err_t send_text_event(const char *action, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    cJSON_AddStringToObject(header, "action", action);
    cJSON_AddStringToObject(header, "task_id", s_task_id);
    cJSON_AddStringToObject(header, "streaming", "duplex");

    cJSON *payload = cJSON_AddObjectToObject(root, "payload");
    cJSON *input = cJSON_AddObjectToObject(payload, "input");
    if (text) {
        cJSON_AddStringToObject(input, "text", text);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    int n = esp_websocket_client_send_text(s_client, json, strlen(json), pdMS_TO_TICKS(5000));
    cJSON_free(json);
    return n < 0 ? ESP_FAIL : ESP_OK;
}

static void make_task_id(void)
{
    snprintf(s_task_id, sizeof(s_task_id), "%08" PRIx32 "%08" PRIx32,
             esp_random(), esp_random());
}

esp_err_t tts_speak(const char *text)
{
    if (!text || !text[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_msg_buf) {
        s_msg_buf = heap_caps_malloc(TTS_MSG_CAP, MALLOC_CAP_SPIRAM);
        if (!s_msg_buf) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "播报前内部空闲 %u 字节，最大连续块 %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (!s_events) {
        s_events = xEventGroupCreate();
        if (!s_events) {
            return ESP_ERR_NO_MEM;
        }
    }
    xEventGroupClearBits(s_events, 0xFFFF);
    resampler_reset();
    s_msg_len = 0;
    make_task_id();

    playback_start();

    static char uri[160];
    snprintf(uri, sizeof(uri), "wss://%s/api-ws/v1/inference", CONFIG_ASSISTANT_WS_HOST);

    static char headers[220];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", CONFIG_ASSISTANT_API_KEY);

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
        playback_stop();
        return ESP_FAIL;
    }
    esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);

    esp_err_t err = esp_websocket_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "启动失败: %s", esp_err_to_name(err));
        playback_stop();
        return err;
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_WS_CONNECTED, pdFALSE, pdFALSE,
                                          pdMS_TO_TICKS(12000));
    if (!(bits & BIT_WS_CONNECTED)) {
        ESP_LOGE(TAG, "连接合成服务超时");
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_ERR_TIMEOUT;
    }

    /* run-task：请求 pcm 格式，裸 PCM 便于直接送喇叭 */
    cJSON *root = cJSON_CreateObject();
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    cJSON_AddStringToObject(header, "action", "run-task");
    cJSON_AddStringToObject(header, "task_id", s_task_id);
    cJSON_AddStringToObject(header, "streaming", "duplex");

    cJSON *payload = cJSON_AddObjectToObject(root, "payload");
    cJSON_AddStringToObject(payload, "task_group", "audio");
    cJSON_AddStringToObject(payload, "task", "tts");
    cJSON_AddStringToObject(payload, "function", "SpeechSynthesizer");
    cJSON_AddStringToObject(payload, "model", cfg_get()->tts_model);
    cJSON_AddObjectToObject(payload, "input");

    cJSON *params = cJSON_AddObjectToObject(payload, "parameters");
    cJSON_AddStringToObject(params, "text_type", "PlainText");
    cJSON_AddStringToObject(params, "voice", cfg_get()->tts_voice);
    cJSON_AddStringToObject(params, "format", "pcm");
    cJSON_AddNumberToObject(params, "sample_rate", TTS_SAMPLE_RATE);
    cJSON_AddNumberToObject(params, "volume", 60);
    cJSON_AddNumberToObject(params, "rate", 1.0);
    cJSON_AddNumberToObject(params, "pitch", 1.0);
    cJSON_AddBoolToObject(params, "enable_ssml", false);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_ERR_NO_MEM;
    }
    int n = esp_websocket_client_send_text(s_client, json, strlen(json), pdMS_TO_TICKS(5000));
    cJSON_free(json);
    if (n < 0) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_FAIL;
    }

    bits = xEventGroupWaitBits(s_events, BIT_TASK_STARTED | BIT_TASK_FAILED, pdFALSE, pdFALSE,
                               pdMS_TO_TICKS(8000));
    if (!(bits & BIT_TASK_STARTED)) {
        ESP_LOGE(TAG, "合成任务启动失败（检查模型与音色是否匹配）");
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_FAIL;
    }

    /* 送文本 */
    if (send_text_event("continue-task", text) != ESP_OK) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_FAIL;
    }
    /* 必须发 finish-task，否则尾部文本不会被合成 */
    if (send_text_event("finish-task", NULL) != ESP_OK) {
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        playback_stop();
        return ESP_FAIL;
    }

    /* 等合成完成：长文本（菜谱做法等）合成+传输可能超过30秒，
     * 放宽到60秒，避免没播完就被掐断 */
    bits = xEventGroupWaitBits(s_events, BIT_TASK_DONE | BIT_TASK_FAILED, pdFALSE, pdFALSE,
                               pdMS_TO_TICKS(60000));
    if (!(bits & (BIT_TASK_DONE | BIT_TASK_FAILED))) {
        ESP_LOGW(TAG, "合成等待超时(60s)，pending=%d", s_pending_samples);
    }

    esp_websocket_client_destroy(s_client);
    s_client = NULL;

    /* 排空播放缓冲：按剩余采样量动态给足时间（16kHz），
     * 长回答缓冲里可能积压十几秒音频，固定20秒会掐尾 */
    int pending = s_pending_samples;
    int drain_ms = pending / 16 + 3000;   /* 采样数/16 ≈ 毫秒，再加3秒余量 */
    if (drain_ms < 20000) drain_ms = 20000;
    if (drain_ms > 90000) drain_ms = 90000;
    playback_drain(drain_ms);
    playback_stop();

    if (!(bits & BIT_TASK_DONE)) {
        ESP_LOGW(TAG, "合成未正常结束");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}