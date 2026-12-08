#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* 电池电量：IO4 ADC，100K/100K 分压（读数x2=电池电压），满电4.2V */
esp_err_t battery_init(void);

/* 电压（伏，已还原分压） */
float battery_voltage(void);

/* 电量百分比 0-100（锂电放电曲线近似：4.2V=100%，3.3V=0%）。
 * 不做充电/USB状态推断：板子无充电状态引脚，电压猜测已多次误判。 */
int battery_percent(void);
