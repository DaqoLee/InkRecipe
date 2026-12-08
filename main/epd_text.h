#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* 在色值画布（SCREEN_WIDTH x SCREEN_HEIGHT，每字节一个六色色值）上排版文字。
 * 字体为工程内置的霞鹜文楷子集（stb_truetype 渲染，抗锯齿边缘映射为黑）。
 * 坐标单位像素，原点左上。 */

esp_err_t epd_text_init(void);

/* 字体：0=黑体(默认) 1=楷体(中文) 2=Georgia衬线 3=Georgia粗 4=Georgia斜 */
void epd_text_font(int id);

/* 单行文字。size 为字号(px)，color 为六色色值。返回文字宽度。 */
int epd_text_draw(uint8_t *canvas, int x, int y, const char *utf8,
                  int size, uint8_t color);

/* 带字距的单行文字（letter spacing，像素）。返回文字宽度。 */
int epd_text_draw_ls(uint8_t *canvas, int x, int y, const char *utf8,
                     int size, uint8_t color, int ls);

/* 测量单行宽度 */
int epd_text_width(const char *utf8, int size);

/* 自动换行段落：在 [x, x+max_w) 内排版，行距 line_gap 额外像素。
 * 返回结束 y（下一行基线顶部）。 */
int epd_text_wrap(uint8_t *canvas, int x, int y, int max_w, const char *utf8,
                  int size, uint8_t color, int line_gap);

/* 水平线 */
void epd_text_hline(uint8_t *canvas, int x0, int x1, int y, int thick, uint8_t color);

/* 实心矩形 */
void epd_text_rect(uint8_t *canvas, int x, int y, int w, int h, uint8_t color);

/* 空心矩形边框 */
void epd_text_frame(uint8_t *canvas, int x, int y, int w, int h, int thick, uint8_t color);

/* 圆角矩形边框（r 为圆角半径） */
void epd_text_rframe(uint8_t *canvas, int x, int y, int w, int h,
                     int thick, int r, uint8_t color);

/* 实心圆角矩形 */
void epd_text_rrect(uint8_t *canvas, int x, int y, int w, int h,
                    int r, uint8_t color);
