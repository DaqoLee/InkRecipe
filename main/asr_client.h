#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

/*
 * 实时语音识别（Paraformer 流式）
 *
 * 用法：
 *   asr_start();
 *   while (还在录音) asr_feed(pcm, samples);
 *   asr_finish(text, sizeof(text));
 */
esp_err_t asr_start(void);

/* 开机预热连接，避免首次按键等待 TLS 握手 */
esp_err_t asr_prewarm(void);

/* 送一段 16kHz/16bit/单声道 PCM */
esp_err_t asr_feed(const int16_t *pcm, int samples);

/* 结束录音，阻塞等待最终识别结果 */
esp_err_t asr_finish(char *out_text, size_t out_size);

/* 放弃本次识别（保留连接，下次可复用） */
void asr_abort(void);

/* 彻底断开连接，下次重新握手 */
void asr_disconnect(void);