#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* 一键开关机管理：
 * - IO8：MOS 上电保持，开机后立即拉高；关机拉低断电
 * - IO18：按键检测（按下=低电平）
 *   单击（<600ms）→ 唤醒对话（350ms 内无第二击才成立）
 *   双击          → 切换屏幕内容
 *   长按 ≥3s     → 显示后台二维码页
 *   单击后2s内长按≥3s → 关机
 */

/* 必须最先调用：拉高 IO8 保持供电 */
esp_err_t power_hold_init(void);

/* 启动按键监测任务 */
esp_err_t power_key_start(void);

/* 主循环轮询：是否有单击请求（取走即清） */
bool power_take_click(void);

/* 主循环轮询：是否有双击请求（取走即清） */
bool power_take_double(void);

/* 主循环轮询：是否有二维码页请求（取走即清） */
bool power_take_qr(void);

/* 主循环轮询：是否有关机请求（取走即清） */
bool power_take_shutdown(void);

/* 拉低 IO8，断电关机（不返回） */
void power_off(void);
