#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

/* 初始化两路 I2S：INMP441 麦克风（输入）+ MAX98357 功放（输出） */
esp_err_t audio_board_init(void);

/* 读取麦克风。out 为单声道 16bit PCM，返回实际写入的采样点数（<0 表示出错）。
 * 内部自动兼容 INMP441 的 L/R 接 GND（左声道）或 3.3V（右声道）两种接法。 */
int audio_board_record(int16_t *out, int max_samples);

/* 播放单声道 16bit PCM */
esp_err_t audio_board_play(const int16_t *mono, int samples);

/* 数字增益，1=原样，2=两倍…（INMP441 无硬件增益寄存器） */
esp_err_t audio_board_set_mic_gain(int multiple);

/* 软件音量 0-100 */
esp_err_t audio_board_set_volume(int volume);

/* 采集的采样率 */
int audio_board_sample_rate(void);