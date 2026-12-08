/*
 * 离线语音唤醒：「你好，千问」
 *
 * 用 esp-sr 的 MultiNet7 中文模型，把 "ni hao qian wen" 定义为命令词，
 * 设备端持续检测，空闲时不上传任何音频。
 * 模型从 flash 的 "model" 分区加载（idf.py flash 会自动烧写 srmodels.bin）。
 */
#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

#include "model_path.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"

#include "wake_word.h"

static const char *TAG = "wake";

#define WAKE_COMMAND_ID   1
#define WAKE_TIMEOUT_MS   6000

static srmodel_list_t *s_models = NULL;
static esp_mn_iface_t *s_mn = NULL;
static model_iface_data_t *s_md = NULL;
static int s_chunk = 0;
static bool s_ready = false;
static int s_noise_floor = 0;
static int64_t s_last_log = 0;

esp_err_t wake_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_models = esp_srmodel_init("model");
    ESP_RETURN_ON_FALSE(s_models, ESP_FAIL, TAG, "模型分区加载失败（是否烧录了 srmodels）");

    char *name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_CHINESE);
    ESP_RETURN_ON_FALSE(name, ESP_FAIL, TAG, "未找到中文 MultiNet 模型");
    ESP_LOGI(TAG, "使用模型: %s", name);

    s_mn = esp_mn_handle_from_name(name);
    ESP_RETURN_ON_FALSE(s_mn, ESP_FAIL, TAG, "模型句柄获取失败");

    s_md = s_mn->create(name, WAKE_TIMEOUT_MS);
    ESP_RETURN_ON_FALSE(s_md, ESP_FAIL, TAG, "模型创建失败");

    esp_mn_commands_alloc(s_mn, s_md);
    /* 中文拼音：小写、无声调、空格分隔 */
    esp_mn_commands_add(WAKE_COMMAND_ID, "ni hao qian wen");
    esp_mn_commands_update();

    s_chunk = s_mn->get_samp_chunksize(s_md);
    ESP_RETURN_ON_FALSE(s_chunk > 0, ESP_FAIL, TAG, "chunk 大小异常");

    /* 阈值 0.55：实测真人命中概率 0.63~0.81，设 0.75 会把正常说话挡掉。
     * 刷屏噪声改由 wake_pause() 屏蔽，不靠提高阈值。 */
    s_mn->set_det_threshold(s_md, 0.42f);

    s_ready = true;
    ESP_LOGI(TAG, "唤醒就绪：说「你好，千问」触发（chunk=%d 样本）", s_chunk);
    return ESP_OK;
}

bool wake_ready(void)
{
    return s_ready;
}

int wake_chunk_samples(void)
{
    return s_chunk;
}

/* 暂停唤醒（开机刷屏等噪声阶段用） */
static bool s_paused = false;

void wake_pause(bool pause)
{
    s_paused = pause;
    if (pause && s_ready) {
        s_mn->clean(s_md);
    }
}

bool wake_feed(const int16_t *pcm, int samples)
{
    if (!s_ready || s_paused || samples != s_chunk) {
        return false;
    }
    /* 电平门限：本板 INMP441 静音底噪均值约 300，固定门槛会误挡人声。
     * 这里用自适应底噪：缓慢跟踪最小均值，只有明显高于底噪才送模型。 */
    int64_t sum = 0;
    int32_t peak = 0;
    for (int i = 0; i < samples; i++) {
        int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        sum += v;
        if (v > peak) {
            peak = v;
        }
    }
    int avg = (int)(sum / samples);
    if (s_noise_floor == 0 || avg < s_noise_floor) {
        s_noise_floor = avg;
    } else {
        s_noise_floor += (avg - s_noise_floor) / 64;   /* 缓慢上移 */
    }
    /* 关键：MultiNet 是流式模型，必须逐帧连续喂入。
     * 任何"低电平就跳过"的过滤都会丢掉唤醒词中间的轻声段，
     * 模型看不到完整utterance，导致永远不命中（实测峰值上万也不触发）。
     * 因此这里不做任何跳过，电平统计仅用于日志。 */
    (void)peak;
    /* 每 5 秒打印一次监听状态，便于确认唤醒是否真的在跑 */
    int64_t now = esp_timer_get_time();
    if (now - s_last_log > 5000000) {
        s_last_log = now;
        ESP_LOGI(TAG, "监听中：底噪=%d 本块均值=%d 峰值=%d", s_noise_floor, avg, (int)peak);
    }
    esp_mn_state_t st = s_mn->detect(s_md, (int16_t *)pcm);
    if (st == ESP_MN_STATE_TIMEOUT) {
        /* 一轮超时，清状态继续听 */
        s_mn->clean(s_md);
        return false;
    }
    if (st == ESP_MN_STATE_DETECTED) {
        esp_mn_results_t *r = s_mn->get_results(s_md);
        bool hit = false;
        for (int i = 0; i < r->num; i++) {
            if (r->command_id[i] == WAKE_COMMAND_ID) {
                ESP_LOGI(TAG, "唤醒词命中 prob=%.2f", (double)r->prob[i]);
                hit = true;
                break;
            }
        }
        /* 一次说话可能连续多帧 DETECTED，清状态做边沿去重 */
        s_mn->clean(s_md);
        return hit;
    }
    return false;
}