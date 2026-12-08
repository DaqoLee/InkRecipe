#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "battery.h"

static const char *TAG = "bat";

/* IO4 = ADC1_CH3 (ESP32-S3) */
#define BAT_ADC_UNIT    ADC_UNIT_1
#define BAT_ADC_CHAN    ADC_CHANNEL_3
#define BAT_DIVIDER     2.0f    /* 100K/100K */

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_cali_ok = false;
static float s_volt = 0.0f;          /* 滤波后端电压 */
static bool s_inited = false;

/* 平滑百分比：只跟随放电曲线，不做任何充电/USB推断。
 * 板子没有充电状态引脚，靠电压猜充电已多次误判（没接电也报满电），
 * 按用户要求彻底去掉充电判断，电量如实反映电压。 */
static float s_pct = -1.0f;

/* 锂电放电曲线分段近似（电压→百分比） */
static int curve_percent(float v)
{
    static const float vt[] = {4.20f,4.06f,3.98f,3.92f,3.87f,3.82f,3.79f,3.77f,3.74f,3.68f,3.45f,3.30f};
    static const int   pt[] = {100,  90,   80,   70,   60,   50,   40,   30,   20,   10,   5,    0};
    if (v >= vt[0]) return 100;
    int n = sizeof(vt)/sizeof(vt[0]);
    for (int i = 0; i < n - 1; i++) {
        if (v >= vt[i+1]) {
            float f = (v - vt[i+1]) / (vt[i] - vt[i+1]);
            return pt[i+1] + (int)(f * (pt[i] - pt[i+1]) + 0.5f);
        }
    }
    return 0;
}

/* 中值滤波：取 9 次采样的中值，去掉 ADC 噪声尖峰 */
static float sample_median(void)
{
    float vals[9];
    int n = 0;
    for (int i = 0; i < 9; i++) {
        int raw = 0, mv = 0;
        if (adc_oneshot_read(s_adc, BAT_ADC_CHAN, &raw) == ESP_OK) {
            float pin_mv;
            if (s_cali_ok && adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
                pin_mv = (float)mv;
            } else {
                pin_mv = raw * 3100.0f / 4095.0f;
            }
            vals[n++] = pin_mv / 1000.0f * BAT_DIVIDER;
        }
    }
    if (n == 0) return s_volt;
    /* 插入排序取中值 */
    for (int i = 1; i < n; i++) {
        float k = vals[i]; int j = i - 1;
        while (j >= 0 && vals[j] > k) { vals[j+1] = vals[j]; j--; }
        vals[j+1] = k;
    }
    return vals[n/2];
}

static void bat_task(void *arg)
{
    while (true) {
        float v = sample_median();
        /* 一阶低通平滑，避免读数跳动 */
        s_volt = (s_volt > 0.1f) ? (s_volt * 0.6f + v * 0.4f) : v;

        int curve = curve_percent(s_volt);
        if (s_pct < 0) {
            s_pct = curve;
        } else {
            /* 向曲线缓慢收敛（每30秒最多±2%），显示平稳且如实跟随电压 */
            if (curve < s_pct) {
                s_pct -= 2.0f;
                if (s_pct < curve) s_pct = curve;
            } else if (curve > s_pct) {
                s_pct += 2.0f;
                if (s_pct > curve) s_pct = curve;
            }
        }
        if (s_pct > 100.0f) s_pct = 100.0f;
        if (s_pct < 0.0f) s_pct = 0.0f;

        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

esp_err_t battery_init(void)
{
    adc_oneshot_unit_init_cfg_t u = { .unit_id = BAT_ADC_UNIT };
    esp_err_t err = adc_oneshot_new_unit(&u, &s_adc);
    if (err != ESP_OK) {
        return err;
    }
    adc_oneshot_chan_cfg_t c = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    adc_oneshot_config_channel(s_adc, BAT_ADC_CHAN, &c);

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cc = {
        .unit_id = BAT_ADC_UNIT,
        .chan = BAT_ADC_CHAN,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    s_cali_ok = (adc_cali_create_scheme_curve_fitting(&cc, &s_cali) == ESP_OK);
#endif
    s_volt = sample_median();
    s_pct = (float)curve_percent(s_volt);
    s_inited = true;
    ESP_LOGI(TAG, "电池电压 %.2fV，电量 %d%%", s_volt, battery_percent());
    xTaskCreate(bat_task, "bat", 3072, NULL, 1, NULL);
    return ESP_OK;
}

float battery_voltage(void)
{
    return s_inited ? s_volt : 0.0f;
}

int battery_percent(void)
{
    if (!s_inited) {
        return 0;
    }
    return (int)(s_pct + 0.5f);
}
