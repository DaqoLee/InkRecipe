#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* 初始化离线唤醒（MultiNet 中文命令「你好千问」）。
 * 模型从 flash 的 "model" 分区加载。失败时返回错误，调用者可降级为仅按键。 */
esp_err_t wake_init(void);

bool wake_ready(void);

/* 检测需要的 chunk 样本数（16kHz 单声道 int16） */
int wake_chunk_samples(void);

/* 喂入一个 chunk。检测到唤醒词返回 true（内部已做去重与状态清理）。 */
bool wake_feed(const int16_t *pcm, int samples);
/* 暂停/恢复唤醒检测。开机刷屏等有噪声的阶段应暂停，避免误唤醒。 */
void wake_pause(bool pause);
