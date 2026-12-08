#pragma once

#include "esp_err.h"

/* 日志落盘模块：
 * - sd_log_init() 尽早调用：接管 esp_log 输出，先存 PSRAM 环形缓冲（串口照常输出）
 * - sd_log_attach_file()：TF 卡挂载成功后调用，把缓冲flush到 /sdcard/voice_log.txt
 *   之后每条日志追加写文件并 fflush，断电/死机前的日志都在卡里。
 *   文件超过 512KB 自动轮转为 voice_log.old（只保留两份）。
 * 卡不存在时静默降级为仅内存缓冲，不影响任何功能。 */
esp_err_t sd_log_init(void);
esp_err_t sd_log_attach_file(void);