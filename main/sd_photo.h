#pragma once

#include "esp_err.h"

/* 挂载 TF 卡（SDMMC 4 线） */
esp_err_t sd_photo_mount(void);

/* 扫描卡根目录第一张 JPG，解码 → 六色映射 → 显示到墨水屏。
 * 全程在调用者任务里执行，内部大块缓冲用 PSRAM。 */
esp_err_t sd_photo_show_first(void);

/* 指定图片渲染到六色画布（白底等比居中），不刷屏。调用者提供 720*480 画布。 */
esp_err_t sd_photo_render_path(const char *path, uint8_t *canvas);

/* 封面渲染：等比缩放居中贴入画布 (x,y,w,h) 区域，不刷屏 */
esp_err_t sd_photo_render_cover(const char *path, uint8_t *canvas,
                                int x, int y, int w, int h);

/* 列出卡内照片（photos/ 上传目录＋根目录），相对路径 */
int sd_photo_list(char names[][64], int max_n);

/* 后台上传保存照片到 photos/ 目录 */
esp_err_t sd_photo_save_upload(const char *name, const uint8_t *data, size_t len);

/* 删除照片（相对路径） */
esp_err_t sd_photo_remove(const char *name);