#pragma once

#include "esp_err.h"

/* IP 定位（城市级）：联网后查一次出口 IP 归属城市，缓存到 NVS。
 * ESP32 无 GPS，用 WiFi 出口 IP 定位，精度到城市，够天气/本地问答用。 */

/* 启动时调用：先载入 NVS 缓存的城市（立即可用） */
void geo_loc_init(void);

/* 联网后调用：查询 IP 定位并更新缓存（阻塞数秒，失败保留旧值） */
esp_err_t geo_loc_refresh(void);

/* 当前定位城市（如"杭州"）；未知返回空串 */
const char *geo_loc_city(void);
