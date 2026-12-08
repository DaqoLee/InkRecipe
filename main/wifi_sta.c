#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "wifi_sta.h"

static const char *TAG = "wifi";

static EventGroupHandle_t s_events;
static bool s_connected = false;

#define BIT_CONNECTED   BIT0

/* 双网络择优：扫描主/备两个 SSID，直接连信号最强（RSSI 最大）的那个。
 * 运行中掉线重连前也重新扫描比较；另有周期检查：当前信号很弱且另一个
 * 明显更强（差 10dB 以上）时主动切换，避免黏在弱信号上。 */
#define FAILS_BEFORE_RESCAN 2      /* 掉线几次后重新扫描择优 */
#define ROAM_CHECK_MS       120000 /* 周期漫游检查：2 分钟 */
#define ROAM_RSSI_WEAK      -75    /* 当前信号弱于此值才考虑切换 */
#define ROAM_RSSI_GAIN      10     /* 另一网络强这么多 dB 才切，防抖 */

static int s_cur = 0;          /* 当前网络索引 0=主 1=备 */
static int s_fails = 0;
static bool s_has_backup = false;
static volatile bool s_switching = false;  /* 主动漫游切换中：断线事件不计数 */
static volatile bool s_boot_scanning = false; /* 开机扫描期间抑制自动connect */

static const char *ssid_of(int i)
{
    return (i == 1) ? CONFIG_ASSISTANT_WIFI_SSID2 : CONFIG_ASSISTANT_WIFI_SSID;
}

static void apply_config(int i)
{
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid_of(i), sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password,
            (i == 1) ? CONFIG_ASSISTANT_WIFI_PASSWORD2 : CONFIG_ASSISTANT_WIFI_PASSWORD,
            sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

/* 扫描两个已配置 SSID，返回信号最强的索引；都扫不到返回 -1。
 * rssi_out 可选返回各网 RSSI（扫不到=-127）。阻塞约 2~4 秒。 */
static int pick_strongest(int rssi_out[2])
{
    int best = -1;
    int rssi[2] = { -127, -127 };
    uint16_t n = 0;
    wifi_scan_config_t sc = { 0 };
    sc.show_hidden = false;
    esp_err_t se = esp_wifi_scan_start(&sc, true);
    if (se != ESP_OK) {
        ESP_LOGW(TAG, "扫描失败(%s)，保持当前网络", esp_err_to_name(se));
    }
    if (se == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        if (n > 24) n = 24;
        wifi_ap_record_t *aps = malloc(sizeof(wifi_ap_record_t) * (n ? n : 1));
        if (aps) {
            if (esp_wifi_scan_get_ap_records(&n, aps) == ESP_OK) {
                for (int i = 0; i < n; i++) {
                    for (int k = 0; k < (s_has_backup ? 2 : 1); k++) {
                        if (strcmp((char *)aps[i].ssid, ssid_of(k)) == 0 &&
                            aps[i].rssi > rssi[k]) {
                            rssi[k] = aps[i].rssi;
                        }
                    }
                }
            }
            free(aps);
        }
    }
    for (int k = 0; k < (s_has_backup ? 2 : 1); k++) {
        if (rssi[k] > -127 && (best < 0 || rssi[k] > rssi[best])) {
            best = k;
        }
    }
    if (rssi_out) {
        rssi_out[0] = rssi[0];
        rssi_out[1] = rssi[1];
    }
    if (best >= 0) {
        ESP_LOGI(TAG, "信号扫描：%s=%ddBm%s，选 %s",
                 ssid_of(0), rssi[0],
                 s_has_backup ? "" : "（无备用）", ssid_of(best));
        if (s_has_backup) {
            ESP_LOGI(TAG, "  备用 %s=%ddBm", ssid_of(1), rssi[1]);
        }
    }
    return best;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_boot_scanning) {
            esp_wifi_connect();
        }
        /* 开机择优期间由主流程扫描后手动 connect */
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        if (s_switching) {
            /* 主动漫游触发的断开：立即连新网络，不计失败 */
            s_switching = false;
            esp_wifi_connect();
            return;
        }
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        s_fails++;
        ESP_LOGW(TAG, "连接断开 (reason=%d，失败%d次)", ev ? ev->reason : -1, s_fails);
        if (s_has_backup && s_fails >= FAILS_BEFORE_RESCAN) {
            s_fails = 0;
            int best = pick_strongest(NULL);
            if (best >= 0 && best != s_cur) {
                s_cur = best;
                apply_config(s_cur);
                ESP_LOGW(TAG, "重连择优：切换到 %s", ssid_of(s_cur));
            }
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "已联网（%s），IP: " IPSTR, ssid_of(s_cur), IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_fails = 0;
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    }
}

/* 周期漫游：当前网络信号弱且另一个明显更强时主动切换 */
static void roam_task(void *arg)
{
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(ROAM_CHECK_MS));
        if (!s_connected || !s_has_backup) {
            continue;
        }
        int rssi[2];
        int best = pick_strongest(rssi);
        if (best < 0 || best == s_cur) {
            continue;
        }
        if (rssi[s_cur] < ROAM_RSSI_WEAK &&
            rssi[best] - rssi[s_cur] >= ROAM_RSSI_GAIN) {
            ESP_LOGW(TAG, "漫游：%s(%ddBm) 弱于 %s(%ddBm)，主动切换",
                     ssid_of(s_cur), rssi[s_cur], ssid_of(best), rssi[best]);
            s_cur = best;
            apply_config(s_cur);
            s_switching = true;
            esp_wifi_disconnect();   /* 断开事件里接着 connect 新网 */
        }
    }
}

esp_err_t wifi_sta_connect(void)
{
    s_events = xEventGroupCreate();
    if (!s_events) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_wifi_event, NULL, NULL));

    s_has_backup = (CONFIG_ASSISTANT_WIFI_SSID2[0] != '\0');
    s_cur = 0;
    s_fails = 0;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    /* 先 start 再扫描（扫描要求驱动已启动），扫描期间抑制自动 connect */
    s_boot_scanning = s_has_backup;
    apply_config(s_cur);
    ESP_ERROR_CHECK(esp_wifi_start());
    if (s_has_backup) {
        vTaskDelay(pdMS_TO_TICKS(100));   /* 等 STA_START 事件处理完 */
        int best = pick_strongest(NULL);
        if (best >= 0) {
            s_cur = best;
            apply_config(s_cur);
        }
        s_boot_scanning = false;
        esp_wifi_connect();
    }

    ESP_LOGI(TAG, "正在连接 Wi-Fi: %s%s", ssid_of(s_cur),
             s_has_backup ? "（双网择优，自动连信号最强的）" : "");

    if (s_has_backup) {
        xTaskCreate(roam_task, "wifi_roam", 3072, NULL, 2, NULL);
    }

    /* 等待联网。失败不放弃：事件回调持续重试并重新扫描择优。 */
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_CONNECTED, pdFALSE, pdFALSE,
                                          pdMS_TO_TICKS(45000));
    if (bits & BIT_CONNECTED) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "45 秒内未拿到 IP，后台继续扫描择优重试");
    return ESP_ERR_TIMEOUT;
}

bool wifi_sta_connected(void)
{
    return s_connected;
}
