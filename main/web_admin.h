#pragma once

#include "esp_err.h"

/* 启动设备自带网页后台（端口 80）。
 * 浏览器访问设备 IP 即可修改音色、模型、角色设定、长期记忆，查看对话记录。 */
esp_err_t web_admin_start(void);