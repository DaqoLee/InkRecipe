#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* 连接 Wi-Fi（阻塞直到拿到 IP 或失败） */
esp_err_t wifi_sta_connect(void);

/* 当前是否已连接并拿到 IP */
bool wifi_sta_connected(void);