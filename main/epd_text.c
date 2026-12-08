/*
 * 画布文字排版：stb_truetype 渲染霞鹜文楷子集。
 * 字体文件由构建系统嵌入（main/fonts/notosans_sub.ttf，
 * 思源黑体 Medium 字重 GB2312 子集，笔画均匀适合墨水屏二值化）。
 * 抗锯齿灰度按阈值二值化到黑色（六色屏文字用黑最清晰）。
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "esp_log.h"
#include "esp_heap_caps.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#include "epd_text.h"
#include "epd/epd_driver.h"

static const char *TAG = "epdtext";

extern const uint8_t font_kai_start[] asm("_binary_wenkai_sub_ttf_start");
extern const uint8_t font_kai_end[]   asm("_binary_wenkai_sub_ttf_end");
/* 英文衬线用 EB Garamond（OFL 开源许可），替代版权字体 Georgia */
extern const uint8_t font_serif_start[]  asm("_binary_ebgaramond_sub_ttf_start");
extern const uint8_t font_serifb_start[] asm("_binary_ebgaramondb_sub_ttf_start");
extern const uint8_t font_serifi_start[] asm("_binary_ebgaramondi_sub_ttf_start");

static stbtt_fontinfo s_fonts[5];
static int s_cur = 0;
static bool s_ready = false;

void epd_text_font(int id)
{
    if (id >= 0 && id < 5) {
        s_cur = id;
    }
}

esp_err_t epd_text_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    const uint8_t *tabs[5] = {font_kai_start, font_kai_start, font_serif_start,
                              font_serifb_start, font_serifi_start};
    for (int i = 0; i < 5; i++) {
        if (!stbtt_InitFont(&s_fonts[i], tabs[i], 0)) {
            ESP_LOGE(TAG, "字体%d初始化失败", i);
            return ESP_FAIL;
        }
    }
    s_ready = true;
    ESP_LOGI(TAG, "字体就绪（文楷%d 字节＋EB Garamond三套）",
             (int)(font_kai_end - font_kai_start));
    return ESP_OK;
}

static stbtt_fontinfo *cur_font(void)
{
    return &s_fonts[s_cur];
}

/* UTF-8 解码，返回码点并推进指针 */
static uint32_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t cp = s[0];
    int extra = 0;
    if (cp >= 0xF0) { cp &= 0x07; extra = 3; }
    else if (cp >= 0xE0) { cp &= 0x0F; extra = 2; }
    else if (cp >= 0xC0) { cp &= 0x1F; extra = 1; }
    else { *p += 1; return cp; }
    for (int i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0) != 0x80) { *p += 1; return 0xFFFD; }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *p += extra + 1;
    return cp;
}

int epd_text_width(const char *utf8, int size)
{
    if (!s_ready || !utf8) {
        return 0;
    }
    float scale = stbtt_ScaleForPixelHeight(cur_font(), (float)size);
    int adv_total = 0;
    int prev = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(cur_font(), (int)cp, &adv, &lsb);
        adv_total += adv;
        if (prev) {
            adv_total += stbtt_GetCodepointKernAdvance(cur_font(), prev, (int)cp);
        }
        prev = (int)cp;
    }
    return (int)(adv_total * scale + 0.5f);
}

static int draw_impl(uint8_t *canvas, int x, int y, const char *utf8,
                     int size, uint8_t color, int ls)
{
    if (!s_ready || !canvas || !utf8) {
        return 0;
    }
    float scale = stbtt_ScaleForPixelHeight(cur_font(), (float)size);
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(cur_font(), &ascent, &descent, &gap);
    int baseline = y + (int)(ascent * scale + 0.5f);

    float fx = (float)x;
    int prev = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(cur_font(), (int)cp, &adv, &lsb);
        if (prev) {
            fx += stbtt_GetCodepointKernAdvance(cur_font(), prev, (int)cp) * scale;
        }
        /* 缺字：画一个空心方框占位，日志可见（正常不该出现） */
        if (stbtt_FindGlyphIndex(cur_font(), (int)cp) == 0 && cp > 0x7F) {
            int bx = (int)(fx + 0.5f), by = baseline - (int)(size * 0.75f);
            int bw = (int)(size * 0.8f);
            for (int t = 0; t < 2; t++) {
                for (int i = 0; i < bw; i++) {
                    int x0 = bx + i, y0 = by + t, y1 = by + bw - 1 - t;
                    if (x0 >= 0 && x0 < SCREEN_WIDTH) {
                        if (y0 >= 0 && y0 < SCREEN_HEIGHT) canvas[y0 * SCREEN_WIDTH + x0] = color;
                        if (y1 >= 0 && y1 < SCREEN_HEIGHT) canvas[y1 * SCREEN_WIDTH + x0] = color;
                    }
                }
                for (int i = 0; i < bw; i++) {
                    int y0 = by + i, x0 = bx + t, x1 = bx + bw - 1 - t;
                    if (y0 >= 0 && y0 < SCREEN_HEIGHT) {
                        if (x0 >= 0 && x0 < SCREEN_WIDTH) canvas[y0 * SCREEN_WIDTH + x0] = color;
                        if (x1 >= 0 && x1 < SCREEN_WIDTH) canvas[y0 * SCREEN_WIDTH + x1] = color;
                    }
                }
            }
            fx += adv * scale + ls;
            prev = (int)cp;
            continue;
        }
        int gw = 0, gh = 0, gx = 0, gy = 0;
        unsigned char *bmp = stbtt_GetCodepointBitmap(cur_font(), scale, scale,
                                                      (int)cp, &gw, &gh, &gx, &gy);
        if (bmp) {
            int px = (int)(fx + 0.5f) + gx;
            int py = baseline + gy;
            for (int row = 0; row < gh; row++) {
                int cy = py + row;
                if (cy < 0 || cy >= SCREEN_HEIGHT) {
                    continue;
                }
                for (int col = 0; col < gw; col++) {
                    int cx = px + col;
                    if (cx < 0 || cx >= SCREEN_WIDTH) {
                        continue;
                    }
                    if (bmp[row * gw + col] >= 96) {
                        canvas[cy * SCREEN_WIDTH + cx] = color;
                    }
                }
            }
            stbtt_FreeBitmap(bmp, NULL);
        }
        fx += adv * scale + ls;
        prev = (int)cp;
    }
    return (int)(fx - x + 0.5f);
}

int epd_text_draw(uint8_t *canvas, int x, int y, const char *utf8,
                  int size, uint8_t color)
{
    return draw_impl(canvas, x, y, utf8, size, color, 0);
}

int epd_text_draw_ls(uint8_t *canvas, int x, int y, const char *utf8,
                     int size, uint8_t color, int ls)
{
    return draw_impl(canvas, x, y, utf8, size, color, ls);
}

/* 找一个换行点：不超过 max_w 的最长前缀（字节数）。
 * 中文可任意字符间断行；英文尽量在空格处断。 */
static size_t fit_prefix(const char *s, int max_w, int size)
{
    size_t len = strlen(s);
    size_t last_space = 0;
    size_t fit = 0;
    const char *p = s;
    size_t consumed = 0;
    while (*p) {
        const char *before = p;
        utf8_next(&p);
        size_t next_consumed = (size_t)(p - s);
        char tmp[512];
        if (next_consumed >= sizeof(tmp)) {
            break;
        }
        memcpy(tmp, s, next_consumed);
        tmp[next_consumed] = '\0';
        if (epd_text_width(tmp, size) > max_w) {
            break;
        }
        fit = next_consumed;
        if (*(p - 1) == ' ') {
            last_space = fit;
        }
        consumed = next_consumed;
        (void)before;
    }
    if (fit == len) {
        return len;
    }
    /* 若截断点落在英文单词中间且前面有空格，回退到空格 */
    if (last_space > 0 && fit < len && s[fit] != ' ' &&
        (unsigned char)s[fit] < 0x80 && (unsigned char)s[last_space] <= 0x80) {
        /* 仅当截断处是 ASCII 字母时回退 */
        char c = s[fit];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            return last_space;
        }
    }
    return fit > 0 ? fit : (size_t)(consumed > 0 ? consumed : 1);
}

int epd_text_wrap(uint8_t *canvas, int x, int y, int max_w, const char *utf8,
                  int size, uint8_t color, int line_gap)
{
    if (!utf8) {
        return y;
    }
    const char *p = utf8;
    int cy = y;
    bool pending_nl = false;   /* 文本中的换行符：断行但不额外空行 */
    while (*p) {
        /* 跳过空白；遇到换行符记录待断行 */
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            if (*p == '\n') {
                pending_nl = true;
            }
            p++;
        }
        if (!*p) {
            break;
        }
        if (pending_nl) {
            cy += size + line_gap;   /* 换行符处强制起新行 */
            pending_nl = false;
        }
        size_t n = fit_prefix(p, max_w, size);
        char line[512];
        if (n >= sizeof(line)) {
            n = sizeof(line) - 1;
        }
        memcpy(line, p, n);
        line[n] = '\0';
        epd_text_draw(canvas, x, cy, line, size, color);
        cy += size + line_gap;
        p += n;
    }
    return cy;
}

void epd_text_hline(uint8_t *canvas, int x0, int x1, int y, int thick, uint8_t color)
{
    for (int t = 0; t < thick; t++) {
        int yy = y + t;
        if (yy < 0 || yy >= SCREEN_HEIGHT) {
            continue;
        }
        for (int x = x0; x < x1 && x < SCREEN_WIDTH; x++) {
            if (x >= 0) {
                canvas[yy * SCREEN_WIDTH + x] = color;
            }
        }
    }
}

void epd_text_rect(uint8_t *canvas, int x, int y, int w, int h, uint8_t color)
{
    for (int yy = y; yy < y + h && yy < SCREEN_HEIGHT; yy++) {
        if (yy < 0) {
            continue;
        }
        for (int xx = x; xx < x + w && xx < SCREEN_WIDTH; xx++) {
            if (xx >= 0) {
                canvas[yy * SCREEN_WIDTH + xx] = color;
            }
        }
    }
}

void epd_text_frame(uint8_t *canvas, int x, int y, int w, int h, int thick, uint8_t color)
{
    epd_text_rect(canvas, x, y, w, thick, color);
    epd_text_rect(canvas, x, y + h - thick, w, thick, color);
    epd_text_rect(canvas, x, y, thick, h, color);
    epd_text_rect(canvas, x + w - thick, y, thick, h, color);
}

void epd_text_rrect(uint8_t *canvas, int x, int y, int w, int h,
                    int r, uint8_t color)
{
    const float rr = (float)r;
    for (int yy = 0; yy < h; yy++) {
        float dy = 0.0f;
        if (yy < r) {
            dy = rr - ((float)yy + 0.5f);
        } else if (yy >= h - r) {
            dy = ((float)yy + 0.5f) - (float)(h - r);
        }
        int inset = 0;
        if (dy > 0.0f) {
            float t = rr * rr - dy * dy;
            inset = r - (int)sqrtf(t > 0 ? t : 0);
        }
        epd_text_rect(canvas, x + inset, y + yy, w - inset * 2, 1, color);
    }
}

void epd_text_rframe(uint8_t *canvas, int x, int y, int w, int h,
                     int thick, int r, uint8_t color)
{
    if (r <= thick) {
        epd_text_frame(canvas, x, y, w, h, thick, color);
        return;
    }
    const float ro = (float)r;
    const float ri = (float)(r - thick);
    for (int yy = 0; yy < h; yy++) {
        float dy = 0.0f;   /* 距圆角圆心的垂直距离（仅圆角行>0） */
        if (yy < r) {
            dy = ro - ((float)yy + 0.5f);
        } else if (yy >= h - r) {
            dy = ((float)yy + 0.5f) - (float)(h - r);
        }
        if (dy <= 0.0f) {
            /* 直边行：左右两条竖边 */
            epd_text_rect(canvas, x, y + yy, thick, 1, color);
            epd_text_rect(canvas, x + w - thick, y + yy, thick, 1, color);
            continue;
        }
        float t = ro * ro - dy * dy;
        int lo = r - (int)sqrtf(t > 0 ? t : 0);   /* 外弧内缩量 */
        if (yy < thick || yy >= h - thick) {
            /* 顶/底边行：整条横边（两端随外弧收进） */
            epd_text_rect(canvas, x + lo, y + yy, w - lo * 2, 1, color);
        } else {
            int li;   /* 内弧内缩量 */
            if (dy < ri) {
                float t2 = ri * ri - dy * dy;
                li = r - (int)sqrtf(t2 > 0 ? t2 : 0);
            } else {
                li = thick;
            }
            if (li > lo) {
                epd_text_rect(canvas, x + lo, y + yy, li - lo, 1, color);
                epd_text_rect(canvas, x + w - li, y + yy, li - lo, 1, color);
            }
        }
    }
}
