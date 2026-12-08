#ifndef EPD_DRIVER_H
#define EPD_DRIVER_H

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

/* 3.7" E6 六色 EPD（JD7601 / GDEH037E01 / OSPTEK EPD037A02）
 *
 * 参数依据已验证的开源驱动 FrameFilm hal_epd_370.c：
 *   - 面板扫描：行宽 720 像素，共 480 行
 *   - 每像素 4bit，每行 720/2 = 360 字节，整帧 172800 字节
 *   - 逐行发送（每行一次 SPI 传输），不是整帧一次性发
 *
 * 注意：这与厂商 bringup 示例的 "480 宽 x 720 行" 是转置关系。
 * 按示例的方向发会导致图像横向重复、噪点（实测）。
 *
 * 对外图像坐标与面板扫描序一致：SCREEN_WIDTH=720（水平）、SCREEN_HEIGHT=480（垂直），
 * 横放观看时人物正立。
 */
#define PANEL_ROW_PIXELS   720              /* 面板每行像素数 */
#define PANEL_ROWS         480              /* 面板行数 */
#define PANEL_LINE_BYTES   (PANEL_ROW_PIXELS / 2)   /* 360 */
#define SCREEN_FRAME_BYTES (PANEL_LINE_BYTES * PANEL_ROWS)  /* 172800 */

/* 对外图像尺寸：横幅 720x480（与面板扫描序一致，横放观看时人物正立） */
#define SCREEN_WIDTH       720
#define SCREEN_HEIGHT      480

/* 面板色值（4bit 字段值，与已验证驱动一致） */
typedef enum {
    SCREEN_COLOR_BLACK  = 0x0,
    SCREEN_COLOR_WHITE  = 0x1,
    SCREEN_COLOR_YELLOW = 0x2,
    SCREEN_COLOR_RED    = 0x3,
    SCREEN_COLOR_BLUE   = 0x5,
    SCREEN_COLOR_GREEN  = 0x6,
} screen_color_t;

esp_err_t screen_driver_init(void);

/* 纯色铺满 */
esp_err_t screen_driver_fill(screen_color_t color);

/* 显示一帧图像：canvas 为 SCREEN_WIDTH*SCREEN_HEIGHT 字节（720x480），
 * 每字节一个色值（screen_color_t），按 canvas[y*SCREEN_WIDTH + x] 组织，
 * 与面板扫描序一致，逐行 4bpp 打包发送。 */
esp_err_t screen_driver_show_canvas(const uint8_t *canvas);

/* 几何测试图：白底 + 四角色块 + 中心黑十字 */
esp_err_t screen_driver_show_test_pattern(void);

esp_err_t screen_driver_deep_sleep(void);

/* 重新初始化面板（长时间空闲或深睡后刷屏前调用） */
esp_err_t screen_driver_reinit(void);

#endif /* EPD_DRIVER_H */