#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"

#include "app_config.h"
#include "audio_board.h"

static const char *TAG = "audio";

static i2s_chan_handle_t s_spk_tx = NULL;   /* MAX98357 */
static i2s_chan_handle_t s_mic_rx = NULL;   /* INMP441 */

/* INMP441 输出 24bit 数据装在 32bit 时隙里，双声道交错读入 */
static int32_t *s_raw_buf = NULL;
static int s_raw_cap = 0;

static int s_mic_gain = 1;      /* 数字增益倍数 */
static int s_volume = 100;      /* 软件音量 0-100 */

/* 播放用立体声缓冲 */
static int16_t *s_play_stereo = NULL;
static int s_play_cap = 0;

static esp_err_t mic_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(MIC_I2S_PORT, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_mic_rx), TAG, "mic new channel");

    /* INMP441：标准 Philips I2S，24bit 数据、32bit 时隙、双声道。
     * 不用 MCLK（该器件只要 BCLK+WS）。 */
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_I2S_BCLK_GPIO,
            .ws   = MIC_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din  = MIC_I2S_DIN_GPIO,
            .invert_flags = { false, false, false },
        },
    };
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    /* 24bit 数据要求 MCLK 倍频 384（即便不引出 MCLK，内部分频也按此计算） */
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_mic_rx, &std_cfg), TAG, "mic init std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_mic_rx), TAG, "mic enable");
    return ESP_OK;
}

static esp_err_t spk_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(SPK_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_spk_tx, NULL), TAG, "spk new channel");

    /* MAX98357：标准 Philips I2S，16bit，无需 MCLK。
     * SD_MODE 引脚悬空时默认 (L+R)/2 输出，双声道写同一数据即可。 */
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPK_I2S_BCLK_GPIO,
            .ws   = SPK_I2S_WS_GPIO,
            .dout = SPK_I2S_DOUT_GPIO,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { false, false, false },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_spk_tx, &std_cfg), TAG, "spk init std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_spk_tx), TAG, "spk enable");
    return ESP_OK;
}

esp_err_t audio_board_init(void)
{
    ESP_RETURN_ON_ERROR(mic_init(), TAG, "mic init");
    ESP_RETURN_ON_ERROR(spk_init(), TAG, "spk init");


    /* BOOT 按键（GPIO0，按下为低） */
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BOOT_BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn), TAG, "boot btn");

    s_mic_gain = CONFIG_ASSISTANT_MIC_GAIN_MULT;
    s_volume = CONFIG_ASSISTANT_SPK_VOLUME;

    ESP_LOGI(TAG, "音频初始化完成：%d Hz，麦克风数字增益 x%d，软件音量 %d",
             AUDIO_SAMPLE_RATE, s_mic_gain, s_volume);
    return ESP_OK;
}

int audio_board_record(int16_t *out, int max_samples)
{
    if (!s_mic_rx || !out || max_samples <= 0) {
        return -1;
    }
    int need = max_samples * 2;   /* 双声道交错 int32 */
    if (need > s_raw_cap) {
        int32_t *p = realloc(s_raw_buf, need * sizeof(int32_t));
        if (!p) {
            return -2;
        }
        s_raw_buf = p;
        s_raw_cap = need;
    }

    size_t got = 0;
    esp_err_t err = i2s_channel_read(s_mic_rx, s_raw_buf, need * sizeof(int32_t),
                                     &got, pdMS_TO_TICKS(1000));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取麦克风失败: %s", esp_err_to_name(err));
        return -3;
    }
    int frames = (int)(got / (2 * sizeof(int32_t)));

    for (int i = 0; i < frames; i++) {
        int32_t l = s_raw_buf[i * 2];
        int32_t r = s_raw_buf[i * 2 + 1];

        /* 自动兼容 L/R 接 GND（左）或 3.3V（右）：
         * INMP441 只在被选中的时隙驱动 SD，另一时隙为高阻（下拉后近 0）。
         * 取绝对值更大的一路即可，两种接法都正确。 */
        int32_t al = l < 0 ? -l : l;
        int32_t ar = r < 0 ? -r : r;
        int32_t v = (al >= ar) ? l : r;

        /* 24bit 数据左对齐在 32bit 里：>>14 得到带增益余量的 16bit
         * （>>16 是原始 16bit，再左移 2 位相当于固定 x4 前置增益，
         *  INMP441 灵敏度低，说话声通常只有满幅的百分之几） */
        int32_t s16 = (v >> 14) * s_mic_gain;

        /* 限幅防破音 */
        if (s16 > 32767) {
            s16 = 32767;
        } else if (s16 < -32768) {
            s16 = -32768;
        }
        out[i] = (int16_t)s16;
    }
    return frames;
}

esp_err_t audio_board_play(const int16_t *mono, int samples)
{
    if (!s_spk_tx || !mono || samples <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    int need = samples * 2;
    if (need > s_play_cap) {
        int16_t *p = realloc(s_play_stereo, need * sizeof(int16_t));
        if (!p) {
            return ESP_ERR_NO_MEM;
        }
        s_play_stereo = p;
        s_play_cap = need;
    }
    for (int i = 0; i < samples; i++) {
        int32_t v = (int32_t)mono[i] * s_volume / 100;
        s_play_stereo[i * 2] = (int16_t)v;
        s_play_stereo[i * 2 + 1] = (int16_t)v;
    }
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_spk_tx, s_play_stereo, need * sizeof(int16_t),
                                      &written, pdMS_TO_TICKS(2000));
    return err;
}

esp_err_t audio_board_set_mic_gain(int multiple)
{
    if (multiple < 1 || multiple > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    s_mic_gain = multiple;
    return ESP_OK;
}

esp_err_t audio_board_set_volume(int volume)
{
    if (volume < 0 || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    s_volume = volume;
    return ESP_OK;
}

int audio_board_sample_rate(void)
{
    return AUDIO_SAMPLE_RATE;
}