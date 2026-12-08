#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "power_mgr.h"

static const char *TAG = "power";

#define PWR_HOLD_GPIO   8
#define PWR_KEY_GPIO    18
#define CLICK_MAX_MS    600      /* 松开时长按时长<此值算一次点击 */
#define DBL_GAP_MS      350      /* 两次点击间隔<此值算双击 */
#define LONG_MS         3000     /* 长按判定时长 */
#define SHUTDOWN_ARM_MS 2000     /* 单击后此窗口内长按=关机，否则长按=二维码 */

static volatile bool s_click = false;
static volatile bool s_dbl = false;
static volatile bool s_shutdown = false;
static volatile bool s_qr = false;

esp_err_t power_hold_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PWR_HOLD_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    gpio_set_level(PWR_HOLD_GPIO, 1);   /* 保持供电 */
    return err;
}

static bool key_pressed(void)
{
    return gpio_get_level(PWR_KEY_GPIO) == 0;   /* 按下=低 */
}

/* 手势状态机：
 * 单击（<600ms 松开）→ 若 350ms 内无第二击：唤醒对话；有第二击：双击换内容
 * 长按 ≥3s → 若最近一次单击在 2s 内（单击后紧接着长按）：关机；否则：二维码页
 */
static void key_task(void *arg)
{
    /* 开机时按键可能还按着（用户按键上电）：先等松开，不算点击 */
    while (key_pressed()) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    bool last = false;
    int64_t down_us = 0;
    bool long_fired = false;
    int64_t last_click_us = 0;      /* 最近一次单击松开时刻 */
    bool click_pending = false;     /* 单击已发生，等双击窗口 */
    bool second_hold = false;       /* 本次按住是单击后的第二击（待定：短按=双击，长按=关机） */
    bool shutdown_armed = false;    /* 单击已成立后 2s 内长按=关机 */

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20));
        bool now = key_pressed();
        int64_t t_us = esp_timer_get_time();

        if (now && !last) {
            vTaskDelay(pdMS_TO_TICKS(30));   /* 消抖 */
            if (!key_pressed()) {
                continue;
            }
            down_us = esp_timer_get_time();
            long_fired = false;
            last = true;
            second_hold = false;
            /* 单击后 350ms 内第二击：先不定性——短按松开=双击，按住3s=关机。
             * （旧逻辑按下立即判双击，导致"单击+长按关机"永远进不了关机分支） */
            if (click_pending && (down_us - last_click_us) / 1000 <= DBL_GAP_MS) {
                click_pending = false;
                second_hold = true;
            }
        } else if (now && last) {
            int held = (int)((esp_timer_get_time() - down_us) / 1000);
            if (!long_fired && held >= LONG_MS) {
                long_fired = true;
                bool armed = second_hold ||
                    (shutdown_armed &&
                     (down_us - last_click_us) / 1000 <= SHUTDOWN_ARM_MS + DBL_GAP_MS);
                second_hold = false;
                shutdown_armed = false;
                if (armed) {
                    ESP_LOGI(TAG, "单击后长按3秒：请求关机");
                    s_shutdown = true;
                } else {
                    ESP_LOGI(TAG, "长按3秒：显示后台二维码");
                    s_qr = true;
                }
            }
        } else if (!now && last) {
            int held = (int)((esp_timer_get_time() - down_us) / 1000);
            if (second_hold && !long_fired && held < CLICK_MAX_MS) {
                /* 第二击短按松开：双击成立 */
                ESP_LOGI(TAG, "双击：换内容");
                s_dbl = true;
                shutdown_armed = false;
            } else if (!long_fired && held >= 60 && held < CLICK_MAX_MS) {
                last_click_us = esp_timer_get_time();
                click_pending = true;
            } else if (!long_fired) {
                click_pending = false;
            }
            second_hold = false;
            last = false;
        }

        /* 双击窗口过期：单击成立 → 唤醒对话，同时武装关机窗口 */
        if (click_pending && !now &&
            (esp_timer_get_time() - last_click_us) / 1000 > DBL_GAP_MS) {
            click_pending = false;
            shutdown_armed = true;
            ESP_LOGI(TAG, "单击：请求对话");
            s_click = true;
        }
        /* 关机武装窗口过期 */
        if (shutdown_armed && !now &&
            (esp_timer_get_time() - last_click_us) / 1000 > SHUTDOWN_ARM_MS + DBL_GAP_MS) {
            shutdown_armed = false;
        }
    }
}

esp_err_t power_key_start(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PWR_KEY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    xTaskCreate(key_task, "pwr_key", 3072, NULL, 4, NULL);
    return ESP_OK;
}

bool power_take_click(void)
{
    bool v = s_click;
    s_click = false;
    return v;
}

bool power_take_double(void)
{
    bool v = s_dbl;
    s_dbl = false;
    return v;
}

bool power_take_qr(void)
{
    bool v = s_qr;
    s_qr = false;
    return v;
}

bool power_take_shutdown(void)
{
    bool v = s_shutdown;
    s_shutdown = false;
    return v;
}

void power_off(void)
{
    ESP_LOGI(TAG, "断电关机");
    vTaskDelay(pdMS_TO_TICKS(100));   /* 等日志落盘 */
    gpio_set_level(PWR_HOLD_GPIO, 0);
    /* USB 供电时不会真断电，停在这里避免继续跑 */
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
