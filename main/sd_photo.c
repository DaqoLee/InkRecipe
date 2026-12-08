/*
 * TF 卡图片 → 3.7" 六色墨水屏
 *
 * 流程：挂载 SD（SDMMC 4线）→ 根目录按名找第一张 .jpg
 *      → esp_new_jpeg 解码 RGB565 → 等比缩放居中到 480x720
 *      → Floyd-Steinberg 抖动映射到六色 → 按列打包 4bit → 刷屏
 *
 * 屏幕数据组织（与官方驱动一致）：
 *   720 列，每列 240 字节；每字节装 2 个像素（高 4bit 是该列中靠前的像素）。
 *   即 frame[col*240 + row/2]，row 为 0..479 方向的像素序号。
 *   本模块把图像宽边映射到 480（row 方向）、高边映射到 720（col 方向），
 *   竖幅照片正好铺满；横幅照片自动居中留白。
 */
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_default_configs.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_common.h"

#include "sd_photo.h"
#include "epd/epd_driver.h"

static const char *TAG = "photo";

#define MOUNT_POINT   "/sdcard"
#define SD_CLK_GPIO   7
#define SD_CMD_GPIO   15
#define SD_D0_GPIO    6
#define SD_D1_GPIO    5
#define SD_D2_GPIO    17
#define SD_D3_GPIO    16

/* 屏幕逻辑尺寸：W 对应驱动 row 方向(480)，H 对应 col 方向(720) */
#define IMG_W   SCREEN_WIDTH    /* 480 */
#define IMG_H   SCREEN_HEIGHT   /* 720 */

static sdmmc_card_t *s_card = NULL;


esp_err_t sd_photo_mount(void)
{
    if (s_card) {
        return ESP_OK;
    }
    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        /* 日志常开1个＋菜谱库读写＋照片回传＋封面下载并发，
         * 4个会耗尽导致 fopen 失败（后台缩略图404的根因） */
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* 排线较长时 40MHz 可能不稳，先用 20MHz 默认速率 */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = SD_CLK_GPIO;
    slot.cmd = SD_CMD_GPIO;
    slot.d0  = SD_D0_GPIO;
    slot.d1  = SD_D1_GPIO;
    slot.d2  = SD_D2_GPIO;
    slot.d3  = SD_D3_GPIO;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TF 卡挂载失败: %s（检查接线与卡是否 FAT32）", esp_err_to_name(err));
        s_card = NULL;
        return err;
    }
    sdmmc_card_print_info(stdout, s_card);
    ESP_LOGI(TAG, "TF 卡已挂载");
    return ESP_OK;
}

/* 根目录按文件名排序收集所有 .jpg/.jpeg 候选（不区分大小写）。
 * 逐个尝试：第一张解码失败（如渐进式 JPEG）时自动试下一张。 */
#define MAX_CANDIDATES 16
static int collect_jpgs(char names[][256], int max_n)
{
    DIR *dir = opendir(MOUNT_POINT);
    if (!dir) {
        return 0;
    }
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && n < max_n) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len < 5 || strncmp(name, "._", 2) == 0) {
            continue;
        }
        const char *ext = name + len - 4;
        const char *ext5 = len >= 6 ? name + len - 5 : NULL;
        bool is_jpg = (strcasecmp(ext, ".jpg") == 0) ||
                      (ext5 && strcasecmp(ext5, ".jpeg") == 0);
        /* 歌曲封面不是用户照片，排除（新版已存 music/ 子目录） */
        if (strcasecmp(name, "music_cover.jpg") == 0) {
            is_jpg = false;
        }
        if (is_jpg) {
            strlcpy(names[n], name, 256);
            n++;
        }
    }
    closedir(dir);
    /* 简单插入排序，保证按文件名顺序 */
    for (int i = 1; i < n; i++) {
        char tmp[256];
        strlcpy(tmp, names[i], sizeof(tmp));
        int j = i - 1;
        while (j >= 0 && strcmp(names[j], tmp) > 0) {
            strlcpy(names[j + 1], names[j], 256);
            j--;
        }
        strlcpy(names[j + 1], tmp, 256);
    }
    if (n == 0) {
        ESP_LOGW(TAG, "卡根目录内容：");
        DIR *d2 = opendir(MOUNT_POINT);
        if (d2) {
            struct dirent *e2;
            int k = 0;
            while ((e2 = readdir(d2)) != NULL && k < 20) {
                ESP_LOGW(TAG, "  %s", e2->d_name);
                k++;
            }
            closedir(d2);
        }
    }
    return n;
}

/* 渐进式 JPEG 检测：SOF2 标记 (FFC2) */
static bool is_progressive(const uint8_t *buf, long len)
{
    for (long i = 0; i + 3 < len && i < 65536; i++) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xC2) {
            return true;
        }
        if (buf[i] == 0xFF && buf[i + 1] == 0xC0) {
            return false; /* 基线 SOF0 先出现 */
        }
    }
    return false;
}

/* 六色 RGB 参照值（E6 墨水屏典型显色，抖动映射用） */
typedef struct { uint8_t r, g, b; uint8_t code; } palette_t;
static const palette_t PALETTE[6] = {
    {  0,   0,   0, SCREEN_COLOR_BLACK },
    {255, 255, 255, SCREEN_COLOR_WHITE },
    {255, 255,   0, SCREEN_COLOR_YELLOW },
    {255,   0,   0, SCREEN_COLOR_RED },
    {  0,   0, 255, SCREEN_COLOR_BLUE },
    {  0, 255,   0, SCREEN_COLOR_GREEN },
};

static uint8_t nearest_color(int r, int g, int b, int *er, int *eg, int *eb)
{
    int best_d = INT32_MAX;
    int best_i = 1;
    for (int i = 0; i < 6; i++) {
        int dr = r - PALETTE[i].r;
        int dg = g - PALETTE[i].g;
        int db = b - PALETTE[i].b;
        int d = dr * dr + dg * dg + db * db;
        if (d < best_d) {
            best_d = d;
            best_i = i;
        }
    }
    *er = r - PALETTE[best_i].r;
    *eg = g - PALETTE[best_i].g;
    *eb = b - PALETTE[best_i].b;
    return PALETTE[best_i].code;
}

/* 流式解码：按官方分块示例，单块缓冲逐块解码，
 * 每块立即最近邻采样进目标画布 small（dw x dh RGB888），不保留整幅图。
 * 非 16 倍数的小图走整幅模式（缓冲小，直接分配）。 */
/* 走 JPEG 段结构读 SOF 宽高（C0/C1/C2 等都认），不经过解码器 */
static bool jpg_dimensions(const uint8_t *buf, long len, int *w, int *h)
{
    if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) {
        return false;
    }
    long pos = 2;
    while (pos + 9 < len) {
        if (buf[pos] != 0xFF) { pos++; continue; }
        uint8_t m = buf[pos + 1];
        if (m == 0xFF) { pos++; continue; }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD9)) { pos += 2; continue; }
        if (pos + 4 > len) {
            return false;
        }
        int seglen = (buf[pos + 2] << 8) | buf[pos + 3];
        if ((m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7) ||
            (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF)) {
            *h = (buf[pos + 5] << 8) | buf[pos + 6];
            *w = (buf[pos + 7] << 8) | buf[pos + 8];
            return *w > 0 && *h > 0;
        }
        if (m == 0xDA) {
            return false;
        }
        pos += 2 + seglen;
    }
    return false;
}

/* 读 SOF 采样因子：0=标准(可解码) 1=非标准1xV(跳过) -1=未知 */
static int jpg_sampling_class(const uint8_t *buf, long len)
{
    if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) {
        return -1;
    }
    long pos = 2;
    while (pos + 10 < len) {
        if (buf[pos] != 0xFF) { pos++; continue; }
        uint8_t m = buf[pos + 1];
        if (m == 0xFF) { pos++; continue; }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD9)) { pos += 2; continue; }
        int seglen = (buf[pos + 2] << 8) | buf[pos + 3];
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            int nc = buf[pos + 9];
            if (nc < 1 || pos + 10 + nc * 3 > len) {
                return -1;
            }
            int h0 = buf[pos + 11] >> 4, v0 = buf[pos + 11] & 0xF;
            bool all_same = true;
            for (int c = 0; c < nc; c++) {
                int hh = buf[pos + 11 + c * 3] >> 4;
                int vv = buf[pos + 11 + c * 3] & 0xF;
                if (hh != h0 || vv != v0) {
                    all_same = false;
                }
            }
            if (all_same && h0 == 1 && v0 == 1) {
                return 0;   /* 4:4:4 */
            }
            if (all_same && h0 == 2 && (v0 == 1 || v0 == 2)) {
                return 0;   /* 4:2:2 / 4:2:0 */
            }
            if (all_same && h0 == 1 && v0 == 2) {
                return 1;   /* 1x2 非标准 */
            }
            return -1;
        }
        if (m == 0xDA) {
            return -1;
        }
        pos += 2 + seglen;
    }
    return -1;
}

static esp_err_t decode_to_small(const char *path, uint8_t *small,
                                 int iw, int ih, int dw, int dh)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_FAIL;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 8 * 1024 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *jpg = heap_caps_malloc(fsz, MALLOC_CAP_SPIRAM);
    if (!jpg) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(jpg, 1, fsz, f);
    fclose(f);
    if ((long)rd != fsz) {
        free(jpg);
        return ESP_FAIL;
    }

    if (is_progressive(jpg, fsz)) {
        ESP_LOGW(TAG, "%s 是渐进式 JPEG，跳过", path);
        free(jpg);
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* 非标准采样（如 1x2 非交错）超出解码器能力，明确跳过。
     * 这类图请在电脑上转成标准 JPEG（见 README 的转换命令）。 */
    if (jpg_sampling_class(jpg, fsz) == 1) {
        ESP_LOGW(TAG, "%s 为非标准采样 JPEG，跳过（电脑上转标准格式即可）", path);
        free(jpg);
        return ESP_ERR_NOT_SUPPORTED;
    }

    jpeg_dec_config_t dcfg = DEFAULT_JPEG_DEC_CONFIG();
    dcfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&dcfg, &dec) != JPEG_ERR_OK) {
        free(jpg);
        return ESP_FAIL;
    }

    jpeg_dec_io_t io = { .inbuf = jpg, .inbuf_len = (int)fsz };
    jpeg_dec_header_info_t info = {0};
    jpeg_error_t jerr = jpeg_dec_parse_header(dec, &io, &info);
    if (jerr != JPEG_ERR_OK) {
        jpeg_dec_close(dec);
        free(jpg);
        ESP_LOGW(TAG, "JPEG 头解析失败: %d，跳过", jerr);
        return ESP_FAIL;
    }

    /* 标准采样大图用分块模式（内存恒定约一块缓冲） */
    bool block_mode = (info.width % 8 == 0) && (info.height % 8 == 0) &&
                      ((long)info.width * info.height > 1000000);
    if (block_mode) {
        jpeg_dec_close(dec);
        dec = NULL;
        jpeg_dec_config_t bcfg = DEFAULT_JPEG_DEC_CONFIG();
        bcfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        bcfg.block_enable = true;
        if (jpeg_dec_open(&bcfg, &dec) != JPEG_ERR_OK) {
            free(jpg);
            return ESP_FAIL;
        }
        io.inbuf = jpg;
        io.inbuf_len = (int)fsz;
        if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK) {
            jpeg_dec_close(dec);
            free(jpg);
            return ESP_FAIL;
        }
    }

    int out_len = 0;
    jpeg_dec_get_outbuf_len(dec, &out_len);
    ESP_LOGI(TAG, "解码缓冲 %d 字节%s", out_len, block_mode ? "（分块模式）" : "");
    uint16_t *buf = jpeg_calloc_align(out_len, 16);
    void *raw_fallback = NULL;
    if (!buf) {
        uint8_t *raw = heap_caps_malloc(out_len + 16, MALLOC_CAP_SPIRAM);
        if (raw) {
            buf = (uint16_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
            raw_fallback = raw;
        }
    }
    if (!buf) {
        jpeg_dec_close(dec);
        free(jpg);
        return ESP_ERR_NO_MEM;
    }
    io.outbuf = (uint8_t *)buf;

    int process_count = 1;
    jpeg_dec_get_process_count(dec, &process_count);

    /* 块行索引用解码输出尺寸 dec_h；
     * 但目标->源的采样比例用原始尺寸 iw/ih（等比，与 dec 尺寸无关） */
    int dec_w = info.width;
    int *map_x = malloc(dw * sizeof(int));
    if (!map_x) {
        jpeg_free_align(buf);
        jpeg_dec_close(dec);
        free(jpg);
        return ESP_ERR_NO_MEM;
    }
    for (int x = 0; x < dw; x++) {
        map_x[x] = x * iw / dw;
    }

    int src_y_base = 0;
    esp_err_t ret = ESP_OK;
    for (int b = 0; b < process_count; b++) {
        jerr = jpeg_dec_process(dec, &io);
        if (jerr != JPEG_ERR_OK) {
            ESP_LOGW(TAG, "解码块 %d 失败: %d", b, jerr);
            ret = ESP_FAIL;
            break;
        }
        int block_lines = io.out_size / (dec_w * 2);
        for (int ty = 0; ty < dh; ty++) {
            int sy = ty * ih / dh;
            if (sy < src_y_base || sy >= src_y_base + block_lines) {
                continue;
            }
            const uint16_t *row = buf + (sy - src_y_base) * dec_w;
            uint8_t *dst = small + ty * dw * 3;
            for (int tx = 0; tx < dw; tx++) {
                uint16_t p = row[map_x[tx]];
                int r = (p >> 11) & 0x1F; r = (r << 3) | (r >> 2);
                int g = (p >> 5) & 0x3F;  g = (g << 2) | (g >> 4);
                int bl = p & 0x1F;        bl = (bl << 3) | (bl >> 2);
                dst[tx * 3] = r; dst[tx * 3 + 1] = g; dst[tx * 3 + 2] = bl;
            }
        }
        src_y_base += block_lines;
        /* 官方示例：outbuf 始终指向同一块缓冲，不推进指针 */
    }

    free(map_x);
    if (raw_fallback) {
        free(raw_fallback);
    } else {
        jpeg_free_align(buf);
    }
    jpeg_dec_close(dec);
    free(jpg);
    return ret;
}

/* 单张图片 → 等比缩放 RGB 小图（PSRAM），尺寸出参 */
static esp_err_t photo_to_small(const char *path, uint8_t **small_out,
                                int *dw_out, int *dh_out)
{
    *small_out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *hdr = malloc(65536);
    if (!hdr) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t hn = fread(hdr, 1, 65536, f);
    fclose(f);
    int iw = 0, ih = 0;
    bool got_dim = jpg_dimensions(hdr, (long)hn, &iw, &ih);
    free(hdr);
    if (!got_dim) {
        return ESP_FAIL;
    }
    float sx = (float)IMG_W / iw, sy = (float)IMG_H / ih;
    float sc = sx < sy ? sx : sy;
    int dw = (int)(iw * sc), dh = (int)(ih * sc);
    if (dw > IMG_W) dw = IMG_W;
    if (dh > IMG_H) dh = IMG_H;
    uint8_t *small = heap_caps_malloc(dw * dh * 3, MALLOC_CAP_SPIRAM);
    if (!small) {
        return ESP_ERR_NO_MEM;
    }
    if (decode_to_small(path, small, iw, ih, dw, dh) != ESP_OK) {
        free(small);
        return ESP_FAIL;
    }
    *small_out = small;
    *dw_out = dw;
    *dh_out = dh;
    return ESP_OK;
}

esp_err_t sd_photo_render_path(const char *path, uint8_t *canvas)
{
    uint8_t *small = NULL;
    int dw = 0, dh = 0;
    esp_err_t err = photo_to_small(path, &small, &dw, &dh);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "解码成功: %s -> %dx%d", path, dw, dh);
    int ox = (IMG_W - dw) / 2, oy = (IMG_H - dh) / 2;

    /* 两行误差缓冲（int16，行宽+2 防越界） */
    int ew = dw + 2;
    int16_t *err_cur = heap_caps_calloc(ew * 3, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *err_nxt = heap_caps_calloc(ew * 3, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!err_cur || !err_nxt) {
        free(err_cur); free(err_nxt);
        free(small);
        return ESP_ERR_NO_MEM;
    }

    for (int y = 0; y < dh; y++) {
        memset(err_nxt, 0, ew * 3 * sizeof(int16_t));
        for (int x = 0; x < dw; x++) {
            uint8_t *src = small + (y * dw + x) * 3;
            int idx = (x + 1) * 3;
            int r = src[0] + err_cur[idx];
            int g = src[1] + err_cur[idx + 1];
            int b = src[2] + err_cur[idx + 2];
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);

            int er, eg, eb;
            uint8_t code = nearest_color(r, g, b, &er, &eg, &eb);
            canvas[(oy + y) * IMG_W + (ox + x)] = code;

            /* FS 权重：右 7/16，下左 3/16，下 5/16，下右 1/16 */
            int i_r = (x + 2) * 3, i_dl = x * 3, i_d = (x + 1) * 3, i_dr = (x + 2) * 3;
            err_cur[i_r]     += er * 7 / 16;
            err_cur[i_r + 1] += eg * 7 / 16;
            err_cur[i_r + 2] += eb * 7 / 16;
            err_nxt[i_dl]     += er * 3 / 16;
            err_nxt[i_dl + 1] += eg * 3 / 16;
            err_nxt[i_dl + 2] += eb * 3 / 16;
            err_nxt[i_d]      += er * 5 / 16;
            err_nxt[i_d + 1]  += eg * 5 / 16;
            err_nxt[i_d + 2]  += eb * 5 / 16;
            err_nxt[i_dr]     += er * 1 / 16;
            err_nxt[i_dr + 1] += eg * 1 / 16;
            err_nxt[i_dr + 2] += eb * 1 / 16;
        }
        int16_t *tmp = err_cur; err_cur = err_nxt; err_nxt = tmp;
    }
    free(err_cur);
    free(err_nxt);
    free(small);
    return ESP_OK;
}

esp_err_t sd_photo_show_first(void)
{
    static char names[MAX_CANDIDATES][256];
    int n = collect_jpgs(names, MAX_CANDIDATES);
    if (n == 0) {
        ESP_LOGW(TAG, "卡根目录没有找到 JPG 图片");
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *canvas = heap_caps_malloc(IMG_W * IMG_H, MALLOC_CAP_SPIRAM);
    if (!canvas) {
        return ESP_ERR_NO_MEM;
    }
    memset(canvas, SCREEN_COLOR_WHITE, IMG_W * IMG_H);
    char path[512];
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), MOUNT_POINT "/%.255s", names[i]);
        ESP_LOGI(TAG, "尝试图片: %s", path);
        if (sd_photo_render_path(path, canvas) == ESP_OK) {
            err = ESP_OK;
            break;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "卡内 %d 张图片都无法解码", n);
        free(canvas);
        return err;
    }
    ESP_LOGI(TAG, "阶段: 开始刷屏（内部空闲 %u 字节）",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    err = screen_driver_show_canvas(canvas);
    free(canvas);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "图片显示完成");
    } else {
        ESP_LOGE(TAG, "刷屏失败: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t sd_photo_render_cover(const char *path, uint8_t *canvas,
                                int x, int y, int w, int h)
{
    /* 封面区域：等比缩放居中到 w×h，抖动后贴入画布指定位置 */
    uint8_t *small = NULL;
    int dw = 0, dh = 0;
    /* 临时改目标尺寸：复用 photo_to_small 的等比逻辑需参数化，
     * 这里直接读尺寸后自行缩放 */
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *hdr = malloc(65536);
    if (!hdr) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t hn = fread(hdr, 1, 65536, f);
    fclose(f);
    int iw = 0, ih = 0;
    bool got = jpg_dimensions(hdr, (long)hn, &iw, &ih);
    free(hdr);
    if (!got) {
        return ESP_FAIL;
    }
    float sc = (float)w / iw < (float)h / ih ? (float)w / iw : (float)h / ih;
    dw = (int)(iw * sc); dh = (int)(ih * sc);
    if (dw > w) dw = w;
    if (dh > h) dh = h;
    small = heap_caps_malloc(dw * dh * 3, MALLOC_CAP_SPIRAM);
    if (!small) {
        return ESP_ERR_NO_MEM;
    }
    if (decode_to_small(path, small, iw, ih, dw, dh) != ESP_OK) {
        free(small);
        return ESP_FAIL;
    }
    int ox = x + (w - dw) / 2, oy = y + (h - dh) / 2;
    int ew = dw + 2;
    int16_t *err_cur = heap_caps_calloc(ew * 3, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *err_nxt = heap_caps_calloc(ew * 3, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!err_cur || !err_nxt) {
        free(err_cur); free(err_nxt); free(small);
        return ESP_ERR_NO_MEM;
    }
    for (int yy = 0; yy < dh; yy++) {
        memset(err_nxt, 0, ew * 3 * sizeof(int16_t));
        for (int xx = 0; xx < dw; xx++) {
            uint8_t *src = small + (yy * dw + xx) * 3;
            int idx = (xx + 1) * 3;
            int r = src[0] + err_cur[idx];
            int g = src[1] + err_cur[idx + 1];
            int b = src[2] + err_cur[idx + 2];
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            int er, eg, eb;
            uint8_t code = nearest_color(r, g, b, &er, &eg, &eb);
            canvas[(oy + yy) * IMG_W + (ox + xx)] = code;
            int i_r = (xx + 2) * 3, i_dl = xx * 3, i_d = (xx + 1) * 3, i_dr = (xx + 2) * 3;
            err_cur[i_r]     += er * 7 / 16;
            err_cur[i_r + 1] += eg * 7 / 16;
            err_cur[i_r + 2] += eb * 7 / 16;
            err_nxt[i_dl]     += er * 3 / 16;
            err_nxt[i_dl + 1] += eg * 3 / 16;
            err_nxt[i_dl + 2] += eb * 3 / 16;
            err_nxt[i_d]      += er * 5 / 16;
            err_nxt[i_d + 1]  += eg * 5 / 16;
            err_nxt[i_d + 2]  += eb * 5 / 16;
            err_nxt[i_dr]     += er * 1 / 16;
            err_nxt[i_dr + 1] += eg * 1 / 16;
            err_nxt[i_dr + 2] += eb * 1 / 16;
        }
        int16_t *tmp = err_cur; err_cur = err_nxt; err_nxt = tmp;
    }
    free(err_cur); free(err_nxt); free(small);
    return ESP_OK;
}

int sd_photo_list(char names[][64], int max_n)
{
    int n = 0;
    /* 上传目录优先 */
    DIR *d = opendir(MOUNT_POINT "/photos");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < max_n) {
            const char *ext = strrchr(e->d_name, '.');
            if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg"))) {
                continue;
            }
            snprintf(names[n], 64, "photos/%.55s", e->d_name);
            n++;
        }
        closedir(d);
    }
    /* 根目录旧照片兼容 */
    static char root[MAX_CANDIDATES][256];
    int rn = collect_jpgs(root, MAX_CANDIDATES);
    for (int i = 0; i < rn && n < max_n; i++) {
        snprintf(names[n], 64, "%.63s", root[i]);
        n++;
    }
    return n;
}

esp_err_t sd_photo_save_upload(const char *name, const uint8_t *data, size_t len)
{
    mkdir(MOUNT_POINT "/photos", 0775);
    char path[512];
    snprintf(path, sizeof(path), MOUNT_POINT "/photos/%.200s", name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return ESP_FAIL;
    }
    size_t wr = fwrite(data, 1, len, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return wr == len ? ESP_OK : ESP_FAIL;
}

esp_err_t sd_photo_remove(const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), MOUNT_POINT "/%.250s", name);
    return unlink(path) == 0 ? ESP_OK : ESP_FAIL;
}