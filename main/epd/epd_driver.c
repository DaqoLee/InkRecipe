/*
 * 3.7" E6 六色 EPD 驱动（JD7601 / GDEH037E01 / OSPTEK EPD037A02）
 *
 * 时序与数据格式移植自已验证的开源实现 FrameFilm hal_epd_370.c：
 *   命令 0xE9(0x01) 初始化 → 0x10 写帧数据（逐行 360 字节 x 480 行）
 *   → 0x04 上电 → 0x12(0x00) 刷新 → 0x02(0x00) 断电
 *   BUSY 低电平表示忙。
 *
 * 面板扫描序：行宽 720 像素、480 行。对外图像坐标为 480x720（竖幅），
 * 内部做转置：panel[row][col] = canvas[col][row]，
 * 即 canvas 的 x（0..479）对应面板行号，y（0..719）对应行内像素。
 */

#include "epd_driver.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "screen";

/* 用户实际接线 */
#define EPD_BUSY_PIN   GPIO_NUM_9
#define EPD_RST_PIN    GPIO_NUM_10
#define EPD_DC_PIN     GPIO_NUM_11
#define EPD_CS_PIN     GPIO_NUM_12
#define EPD_SCK_PIN    GPIO_NUM_13
#define EPD_SDIN_PIN   GPIO_NUM_14

#define EPD_SPI_HOST        SPI2_HOST
#define EPD_SPI_CLOCK_HZ    (10 * 1000 * 1000)

#define CMD_SOFT_START   0xE9
#define CMD_POF          0x02
#define CMD_PON          0x04
#define CMD_DSLP         0x07
#define CMD_DTM1         0x10
#define CMD_REF          0x12

#define BUSY_TIMEOUT_INIT_MS     15000
#define BUSY_TIMEOUT_POWER_MS    60000
#define BUSY_TIMEOUT_REFRESH_MS  120000

static spi_device_handle_t s_spi;
static SemaphoreHandle_t s_lock;
static bool s_inited;

/* 内部 DMA 弹跳缓冲：S3 的 SPI DMA 直读 PSRAM 不可靠 */
static uint8_t *s_line_buf;

static void cs_low(void)  { gpio_set_level(EPD_CS_PIN, 0); }
static void cs_high(void) { gpio_set_level(EPD_CS_PIN, 1); }

static esp_err_t wait_busy(uint32_t timeout_ms)
{
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (gpio_get_level(EPD_BUSY_PIN) == 0) {   /* 低 = 忙 */
        if (xTaskGetTickCount() > deadline) {
            ESP_LOGE(TAG, "BUSY timeout");
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

static esp_err_t write_cmd(uint8_t cmd)
{
    spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &cmd,
    };
    cs_low();
    gpio_set_level(EPD_DC_PIN, 0);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    cs_high();
    return err;
}

static esp_err_t write_data_byte(uint8_t d)
{
    spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &d,
    };
    cs_low();
    gpio_set_level(EPD_DC_PIN, 1);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    cs_high();
    return err;
}

/* 发送一行（len 字节）。data 可在 PSRAM，内部拷进 DMA 缓冲。 */
static esp_err_t write_line(const uint8_t *data, size_t len)
{
    if (len > PANEL_LINE_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_line_buf, data, len);
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = s_line_buf,
    };
    cs_low();
    gpio_set_level(EPD_DC_PIN, 1);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    cs_high();
    return err;
}

static esp_err_t hw_reset(void)
{
    gpio_set_level(EPD_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(wait_busy(BUSY_TIMEOUT_INIT_MS), TAG, "reset busy");
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

static esp_err_t refresh_seq(void)
{
    ESP_RETURN_ON_ERROR(write_cmd(CMD_PON), TAG, "PON");
    ESP_RETURN_ON_ERROR(wait_busy(BUSY_TIMEOUT_POWER_MS), TAG, "PON busy");
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_RETURN_ON_ERROR(write_cmd(CMD_REF), TAG, "REF");
    ESP_RETURN_ON_ERROR(write_data_byte(0x00), TAG, "REF data");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(wait_busy(BUSY_TIMEOUT_REFRESH_MS), TAG, "REF busy");

    ESP_RETURN_ON_ERROR(write_cmd(CMD_POF), TAG, "POF");
    ESP_RETURN_ON_ERROR(write_data_byte(0x00), TAG, "POF data");
    ESP_RETURN_ON_ERROR(wait_busy(BUSY_TIMEOUT_POWER_MS), TAG, "POF busy");
    vTaskDelay(pdMS_TO_TICKS(20));
    return ESP_OK;
}

esp_err_t screen_driver_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    s_line_buf = heap_caps_malloc(PANEL_LINE_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_line_buf) {
        return ESP_ERR_NO_MEM;
    }

    gpio_config_t out = {
        .pin_bit_mask = (1ULL << EPD_DC_PIN) | (1ULL << EPD_RST_PIN) | (1ULL << EPD_CS_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "gpio out");
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << EPD_BUSY_PIN),
        .mode = GPIO_MODE_INPUT,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "gpio busy");

    cs_high();
    gpio_set_level(EPD_RST_PIN, 1);
    gpio_set_level(EPD_DC_PIN, 1);

    spi_bus_config_t bus = {
        .mosi_io_num = EPD_SDIN_PIN,
        .miso_io_num = -1,
        .sclk_io_num = EPD_SCK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = PANEL_LINE_BYTES,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    /* CS/DC 由软件控制，故 spics_io_num = -1 */
    spi_device_interface_config_t dev = {
        .clock_speed_hz = EPD_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(EPD_SPI_HOST, &dev, &s_spi), TAG, "spi dev");

    ESP_LOGI(TAG, "pins BUSY=%d RST=%d DC=%d CS=%d SCK=%d SDIN=%d",
             EPD_BUSY_PIN, EPD_RST_PIN, EPD_DC_PIN, EPD_CS_PIN, EPD_SCK_PIN, EPD_SDIN_PIN);

    ESP_RETURN_ON_ERROR(hw_reset(), TAG, "reset");
    ESP_RETURN_ON_ERROR(write_cmd(CMD_SOFT_START), TAG, "soft start");
    ESP_RETURN_ON_ERROR(write_data_byte(0x01), TAG, "soft start data");

    s_inited = true;
    ESP_LOGI(TAG, "EPD ready: 面板 %d 像素/行 x %d 行, %d 字节/行",
             PANEL_ROW_PIXELS, PANEL_ROWS, PANEL_LINE_BYTES);
    return ESP_OK;
}

esp_err_t screen_driver_fill(screen_color_t color)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t line[PANEL_LINE_BYTES];
    memset(line, (uint8_t)((color << 4) | color), sizeof(line));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = write_cmd(CMD_DTM1);
    if (err == ESP_OK) {
        err = wait_busy(BUSY_TIMEOUT_INIT_MS);
    }
    for (int row = 0; err == ESP_OK && row < PANEL_ROWS; row++) {
        err = write_line(line, PANEL_LINE_BYTES);
    }
    if (err == ESP_OK) {
        err = refresh_seq();
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t screen_driver_show_canvas(const uint8_t *canvas)
{
    if (!s_inited || !canvas) {
        return ESP_ERR_INVALID_ARG;
    }
    /* canvas 与面板扫描序一致：row(0..479) 为垂直方向，col(0..719) 为水平方向。
     * line[j] = (canvas[row][2j] << 4) | canvas[row][2j+1] */
    uint8_t line[PANEL_LINE_BYTES];

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = write_cmd(CMD_DTM1);
    if (err == ESP_OK) {
        err = wait_busy(BUSY_TIMEOUT_INIT_MS);
    }
    /* 旋转180°：面板行 = SCREEN_HEIGHT-1-canvas_y，行内像素倒序 */
    for (int row = 0; err == ESP_OK && row < PANEL_ROWS; row++) {
        const uint8_t *src = canvas + (size_t)(SCREEN_HEIGHT - 1 - row) * SCREEN_WIDTH;
        for (int j = 0; j < PANEL_LINE_BYTES; j++) {
            int x0 = SCREEN_WIDTH - 1 - 2 * j;
            line[j] = (uint8_t)((src[x0] << 4) | (src[x0 - 1] & 0x0F));
        }
        err = write_line(line, PANEL_LINE_BYTES);
    }
    if (err == ESP_OK) {
        err = refresh_seq();
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t screen_driver_show_test_pattern(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t *canvas = heap_caps_malloc(SCREEN_WIDTH * SCREEN_HEIGHT, MALLOC_CAP_SPIRAM);
    if (!canvas) {
        return ESP_ERR_NO_MEM;
    }
    memset(canvas, SCREEN_COLOR_WHITE, SCREEN_WIDTH * SCREEN_HEIGHT);

    const int bw = SCREEN_WIDTH / 4;    /* 180 */
    const int bh = SCREEN_HEIGHT / 4;   /* 120 */
    const int cx = SCREEN_WIDTH / 2, cy = SCREEN_HEIGHT / 2;
    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        for (int x = 0; x < SCREEN_WIDTH; x++) {
            int c = -1;
            if (x < bw && y < bh) {
                c = SCREEN_COLOR_BLACK;
            } else if (x >= SCREEN_WIDTH - bw && y < bh) {
                c = SCREEN_COLOR_RED;
            } else if (x < bw && y >= SCREEN_HEIGHT - bh) {
                c = SCREEN_COLOR_BLUE;
            } else if (x >= SCREEN_WIDTH - bw && y >= SCREEN_HEIGHT - bh) {
                c = SCREEN_COLOR_GREEN;
            }
            if ((abs(x - cx) < 100 && abs(y - cy) < 10) ||
                (abs(y - cy) < 100 && abs(x - cx) < 10)) {
                c = SCREEN_COLOR_BLACK;
            }
            if (c >= 0) {
                canvas[(size_t)y * SCREEN_WIDTH + x] = (uint8_t)c;
            }
        }
    }
    esp_err_t err = screen_driver_show_canvas(canvas);
    free(canvas);
    ESP_LOGI(TAG, "test pattern: %s", esp_err_to_name(err));
    return err;
}

esp_err_t screen_driver_deep_sleep(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = write_cmd(CMD_DSLP);
    if (err == ESP_OK) {
        err = write_data_byte(0xA5);
    }
    xSemaphoreGive(s_lock);
    return err;
}
esp_err_t screen_driver_reinit(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = hw_reset();
    if (err == ESP_OK) {
        err = write_cmd(CMD_SOFT_START);
    }
    if (err == ESP_OK) {
        err = write_data_byte(0x01);
    }
    xSemaphoreGive(s_lock);
    return err;
}
