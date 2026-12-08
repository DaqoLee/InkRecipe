/*
 * 屏幕内容调度：名言日历 / 饭点菜谱
 *
 * 时段（本地时间，SNTP 校时后可用）：
 *   早餐 07:00-09:00，午餐 12:00-13:30，晚餐 18:00-19:30 → 两道菜推荐
 *   其余时间 → 英语名言日历
 * 开机先显示 TF 卡照片（保留原行为），到第一个时段边界再切换。
 * 独立低优先级任务运行，刷屏期间语音交互不受影响。
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"

#include "display_content.h"
#include "epd/epd_driver.h"
#include "epd_text.h"
#include "sd_photo.h"
#include "llm_client.h"
#include "wifi_sta.h"
#include "dish_lib.h"
#include "battery.h"
#include "music_rec.h"
#include "app_cfg.h"
#include "nvs.h"
#include "qrcode.h"
#include "esp_netif.h"

static const char *TAG = "display";

#define BLACK  SCREEN_COLOR_BLACK
#define WHITE  SCREEN_COLOR_WHITE
#define RED    SCREEN_COLOR_RED
#define BLUE   SCREEN_COLOR_BLUE
#define GREEN  SCREEN_COLOR_GREEN
#define YELLOW SCREEN_COLOR_YELLOW

/* ---------- 内置内容 ---------- */

typedef struct { const char *en; const char *zh; const char *who; } quote_t;
static const quote_t QUOTES[] = {
    {"Stay hungry, stay foolish.", "求知若饥，虚心若愚。", "Steve Jobs"},
    {"Simplicity is the ultimate sophistication.", "简约是极致的复杂。", "Leonardo da Vinci"},
    {"The best way to predict the future is to create it.", "预测未来最好的方式是创造它。", "Peter Drucker"},
    {"It always seems impossible until it is done.", "事情在完成之前总是看似不可能。", "Nelson Mandela"},
    {"Well done is better than well said.", "做好胜过说好。", "Benjamin Franklin"},
    {"Action is the foundational key to all success.", "行动是一切成功的基石。", "Pablo Picasso"},
    {"What we think, we become.", "我们的思想造就我们自己。", "Buddha"},
    {"A journey of a thousand miles begins with a single step.", "千里之行，始于足下。", "Lao Tzu"},
    {"Life is what happens when you are busy making other plans.", "生活总在你忙于计划时悄然发生。", "John Lennon"},
    {"Do what you can, with what you have, where you are.", "立足当下，尽你所能。", "Theodore Roosevelt"},
    {"Everything you can imagine is real.", "你能想象的一切都是真实的。", "Pablo Picasso"},
    {"Turn your wounds into wisdom.", "把伤痕化作智慧。", "Oprah Winfrey"},
    {"The only way to do great work is to love what you do.", "成就伟业的唯一途径是热爱所做之事。", "Steve Jobs"},
    {"In the middle of difficulty lies opportunity.", "困难之中蕴藏机遇。", "Albert Einstein"},
};
#define N_QUOTES (int)(sizeof(QUOTES)/sizeof(QUOTES[0]))


/* 最近推荐过的菜名（环形），用于大模型排除与兜底去重 */
#define RECENT_MAX 16
static char (*s_recent)[48];      /* PSRAM */
static int s_recent_n = 0;
static uint32_t s_dish_seq = 0;

static void recent_add(const char *name)
{
    if (!name || !name[0]) {
        return;
    }
    for (int i = 0; i < s_recent_n; i++) {
        if (strcmp(s_recent[i], name) == 0) {
            return;
        }
    }
    int idx = s_recent_n < RECENT_MAX ? s_recent_n : (s_dish_seq % RECENT_MAX);
    strlcpy(s_recent[idx], name, sizeof(s_recent[idx]));
    if (s_recent_n < RECENT_MAX) {
        s_recent_n++;
    }
}

static bool recent_has(const char *name)
{
    for (int i = 0; i < s_recent_n; i++) {
        if (strcmp(s_recent[i], name) == 0) {
            return true;
        }
    }
    return false;
}

/* ---------- 时段判定 ---------- */

typedef enum { SLOT_QUOTE = 0, SLOT_BREAKFAST, SLOT_LUNCH, SLOT_DINNER } slot_t;

static slot_t slot_of(const struct tm *tm)
{
#ifdef CONFIG_DISPLAY_TEST_DINNER
    return SLOT_DINNER;   /* 测试：强制菜谱页 */
#else
    int m = tm->tm_hour * 60 + tm->tm_min;
    if (m >= 11*60 && m < 13*60)   return SLOT_LUNCH;    /* 11:00-13:00 */
    if (m >= 17*60 && m < 19*60)   return SLOT_DINNER;   /* 17:00-19:00 */
    return SLOT_QUOTE;
#endif
}

static const char *slot_name(slot_t s)
{
    switch (s) {
    case SLOT_BREAKFAST: return "早餐";
    case SLOT_LUNCH:     return "午餐";
    case SLOT_DINNER:    return "晚餐";
    default:             return "日历";
    }
}

static slot_t meal_to_slot(display_meal_t m)
{
    switch (m) {
    case DISPLAY_MEAL_BREAKFAST: return SLOT_BREAKFAST;
    case DISPLAY_MEAL_LUNCH:     return SLOT_LUNCH;
    case DISPLAY_MEAL_DINNER:    return SLOT_DINNER;
    default:                     return SLOT_LUNCH;
    }
}

/* ---------- 画布辅助 ---------- */

static uint8_t *new_canvas(void)
{
    uint8_t *c = heap_caps_malloc(SCREEN_WIDTH * SCREEN_HEIGHT, MALLOC_CAP_SPIRAM);
    if (c) {
        memset(c, WHITE, SCREEN_WIDTH * SCREEN_HEIGHT);
    }
    return c;
}

static const char *WEEKDAY[] = {"日","一","二","三","四","五","六"};

/* 顶栏右上角电量：百分比（白字绿底），低于20%用黄字提醒 */
static void draw_battery_badge_on(uint8_t *cv, bool on_green)
{
    char t[24];
    int pct = battery_percent();
    /* 始终按真实电量显示百分比与填充，不做充电推断 */
    snprintf(t, sizeof(t), "%d%%", pct);
    bool low = pct < 20;
    uint8_t col = low ? (on_green ? YELLOW : RED) : (on_green ? WHITE : BLACK);
    /* 文字与图标等高（18px），同一水平线垂直居中 */
    const int ih = 18;
    int ty = on_green ? 18 : 22;          /* 图标顶部 y */
    int fs = 18;
    int tw = epd_text_width(t, fs);
    epd_text_draw(cv, SCREEN_WIDTH - 20 - tw, ty, t, fs, col);

    /* 电池图标：外框34x18＋右侧电极，内部按电量填充 */
    int iw = 34;
    int ix = SCREEN_WIDTH - 20 - tw - 12 - iw;
    epd_text_frame(cv, ix, ty, iw, ih, 2, col);
    epd_text_rect(cv, ix + iw, ty + 5, 3, 8, col);   /* 电极 */
    int fill_w = (iw - 6) * pct / 100;
    if (fill_w > 0) {
        epd_text_rect(cv, ix + 3, ty + 3, fill_w, ih - 6, col);
    }
}

/* ---------- 名言日历页 ---------- */

/* 字体编号（epd_text_font）：0/1楷体(设计稿基础字体) 2Georgia 3Georgia粗 4Georgia斜。
 * 设计稿 CSS 字号按各字体行高系数换算成 stb 字号，保证可见字形与设计稿一致：
 * 楷体系数1.184、Georgia 1.136、黑体1.448。 */
#define F_SANS  0
#define F_KAI   1
#define F_SERIF 2
#define F_SERIFB 3
#define F_SERIFI 4

static void render_quote_idx(uint8_t *cv, const struct tm *tm, int quote_idx)
{
    /* 左侧红色日期侧栏：宽236，通到屏底（页脚提示已去掉，不再留空带） */
    const int side_w = 236;
    epd_text_rect(cv, 0, 0, side_w, SCREEN_HEIGHT, RED);
    char ym[32], day[8], wk[24];
    snprintf(ym, sizeof(ym), "%d · %d月", tm->tm_year + 1900, tm->tm_mon + 1);
    snprintf(day, sizeof(day), "%d", tm->tm_mday);
    snprintf(wk, sizeof(wk), "星期%s", WEEKDAY[tm->tm_wday]);

    /* 侧栏三行垂直居中（CSS: ym17+ls2 / day118 Georgia粗 / wk21+ls4+mt6） */
    epd_text_font(F_KAI);
    int w_ym = epd_text_width(ym, 20) + 2 * 8;
    int w_wk = epd_text_width(wk, 25) + 4 * 3;
    epd_text_font(F_SERIFB);
    int h_day = 124;                      /* 118px 可见数字高 */
    int block = 24 + 0 + h_day + 6 + 30;  /* ym行高+day+mt6+wk行高 */
    int sy = (SCREEN_HEIGHT - block) / 2;
    epd_text_font(F_KAI);
    epd_text_draw_ls(cv, 26, sy, ym, 20, WHITE, 2);
    epd_text_font(F_SERIFB);
    epd_text_draw(cv, 26, sy + 24, day, 124, WHITE);
    epd_text_font(F_KAI);
    epd_text_draw_ls(cv, 26, sy + 24 + h_day + 6, wk, 25, WHITE, 4);
    (void)w_ym; (void)w_wk;

    /* 右侧引言区：x266 起，宽424（CSS padding 34/30）——A-1 原版样式 */
    const quote_t *q = &QUOTES[((quote_idx % N_QUOTES) + N_QUOTES) % N_QUOTES];
    const int rx = side_w + 30;
    const int rw = SCREEN_WIDTH - rx - 30;

    /* 右上区域留给电池角标，不放装饰彩点 */

    /* 蓝底圆角标签"每日一言"（CSS14 白字 ls3 pad2/14 圆角4） */
    epd_text_font(F_KAI);
    const char *qt = "每日一言";
    int qt_w = epd_text_width(qt, 17) + 3 * 3 + 28;
    epd_text_rrect(cv, rx, 34, qt_w, 25, 4, BLUE);
    epd_text_draw_ls(cv, rx + 14, 38, qt, 17, WHITE, 3);

    epd_text_font(F_SERIFI);
    int y = epd_text_wrap(cv, rx, 73, rw, q->en, 28, BLACK, 6); /* CSS24 斜体 lh1.42 */
    epd_text_font(F_KAI);
    y = epd_text_wrap(cv, rx, y + 14, rw, q->zh, 25, BLACK, 6); /* CSS21 楷体 */

    /* 绿胶囊署名（右对齐，mt16）；页脚空带已去掉，
     * 署名下沉利用底部空间：距屏底至少24px，短引言时直接沉底 */
    char who[64];
    snprintf(who, sizeof(who), "—— %s", q->who);
    int w = epd_text_width(who, 18);
    int cap_w = w + 28, cap_h = 26, cap_y = y + 16;
    int cap_floor = SCREEN_HEIGHT - 24 - cap_h;
    if (cap_y < cap_floor) cap_y = cap_floor;
    epd_text_rrect(cv, SCREEN_WIDTH - 30 - cap_w, cap_y, cap_w, cap_h, 13, GREEN);
    epd_text_draw(cv, SCREEN_WIDTH - 30 - cap_w + 14, cap_y + 4, who, 18, WHITE);

    epd_text_font(F_SANS);
    draw_battery_badge_on(cv, false);
    epd_text_font(F_SANS);
}

static void render_quote(uint8_t *cv, const struct tm *tm)
{
    render_quote_idx(cv, tm, tm->tm_yday);
}

/* ---------- 菜谱页 ---------- */

/* 内置兜底：按日期+餐别选两道不重复的菜 */
static void fallback_recipes(const struct tm *tm, slot_t slot, display_recipe_t out[2])
{
    (void)tm;
    if (dish_lib_count() == 0) {
        dish_lib_load();
    }
    int total = dish_lib_count();
    if (total == 0) {
        for (int i = 0; i < 2; i++) {
            snprintf(out[i].title, sizeof(out[i].title), "番茄炒蛋");
            snprintf(out[i].ing, sizeof(out[i].ing), "番茄2个、鸡蛋3个");
            snprintf(out[i].seasoning, sizeof(out[i].seasoning), "盐、糖少许、食用油");
            snprintf(out[i].steps, sizeof(out[i].steps), "1 炒蛋盛出。2 炒番茄出汁。3 混合调味。");
        }
        return;
    }
    const char *want = (slot == SLOT_BREAKFAST) ? "breakfast" :
                       (slot == SLOT_LUNCH) ? "lunch" :
                       (slot == SLOT_DINNER) ? "dinner" : "any";
    if (s_dish_seq == 0) {
        s_dish_seq = (uint32_t)time(NULL) | 1u;
    }
    for (int i = 0; i < 2; i++) {
        dish_item_t d;
        bool got = false;
        /* 先在本餐别+通用里找未推荐过的 */
        for (int tries = 0; tries < total * 2; tries++) {
            s_dish_seq++;
            int idx = (int)((s_dish_seq * 7 + (uint32_t)slot * 3 + i * 4) % total);
            if (!dish_lib_get(idx, &d)) {
                continue;
            }
            bool meal_ok = (strcmp(d.meal, "any") == 0) || (strcmp(d.meal, want) == 0);
            if (meal_ok && !recent_has(d.name)) {
                got = true;
                break;
            }
        }
        /* 餐别内都推荐过则放宽到全库 */
        if (!got) {
            for (int tries = 0; tries < total; tries++) {
                s_dish_seq++;
                int idx = (int)((s_dish_seq * 5 + i) % total);
                if (dish_lib_get(idx, &d) && !recent_has(d.name)) {
                    got = true;
                    break;
                }
            }
        }
        if (!got) {
            dish_lib_get((int)(s_dish_seq % total), &d);
        }
        snprintf(out[i].title, sizeof(out[i].title), "%s", d.name);
        snprintf(out[i].ing, sizeof(out[i].ing), "%s", d.ing);
        snprintf(out[i].seasoning, sizeof(out[i].seasoning), "%s", d.seasoning);
        snprintf(out[i].steps, sizeof(out[i].steps), "%s", d.steps);
        recent_add(d.name);
    }
}

/* 大模型生成两道菜；失败返回 false */
static bool llm_recipes(const struct tm *tm, slot_t slot, display_recipe_t out[2])
{
    char *user = heap_caps_malloc(700, MALLOC_CAP_SPIRAM);
    char *buf = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    if (!user || !buf) {
        free(user);
        free(buf);
        return false;
    }
    int off = snprintf(user, 700,
             "今天是%d年%d月%d日，推荐适合%s的两道家常菜，要和平时不同的新菜。",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, slot_name(slot));
    if (s_recent_n > 0 && off < 700 - 40) {
        off += snprintf(user + off, 700 - off, "最近已推荐过、本次禁止再选：");
        for (int i = 0; i < s_recent_n && off < 700 - 60; i++) {
            off += snprintf(user + off, 700 - off, "%s、", s_recent[i]);
        }
    }
    esp_err_t err = llm_generate(
        "你是家庭厨师。只输出JSON数组，恰好2个元素，不要输出其他文字。"
        "每个元素格式：{\"name\":\"菜名不超过7字\",\"ingredients\":\"主辅料与用量，顿号分隔，25到35字\","
        "\"seasoning\":\"调料与用量，顿号分隔，15到25字\","
        "\"steps\":\"3步做法，每步以1 2 3编号，每步20到28字写清火候和用量，总长65到85字\"}。"
        "食材只写菜肉蛋菜蔬等主辅料；盐糖酱油醋油等调味品一律写进seasoning。"
        "菜要常见好做，两道菜不重复。",
        user, buf, 2048, 700);
    free(user);
    if (err != ESP_OK) {
        free(buf);
        return false;
    }
    /* 容错：截取首个 [ 到末个 ] */
    char *a = strchr(buf, '[');
    char *b = a ? strrchr(a, ']') : NULL;
    if (!a || !b || b <= a) {
        free(buf);
        return false;
    }
    b[1] = '\0';
    cJSON *arr = cJSON_Parse(a);
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < 2) {
        cJSON_Delete(arr);
        free(buf);
        return false;
    }
    bool ok = true;
    for (int i = 0; i < 2; i++) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        cJSON *n = cJSON_GetObjectItem(it, "name");
        cJSON *g = cJSON_GetObjectItem(it, "ingredients");
        cJSON *se = cJSON_GetObjectItem(it, "seasoning");
        cJSON *s = cJSON_GetObjectItem(it, "steps");
        if (!cJSON_IsString(n) || !cJSON_IsString(g) || !cJSON_IsString(s)) {
            ok = false;
            break;
        }
        strlcpy(out[i].title, n->valuestring, sizeof(out[i].title));
        strlcpy(out[i].ing, g->valuestring, sizeof(out[i].ing));
        strlcpy(out[i].seasoning, cJSON_IsString(se) ? se->valuestring : "",
                sizeof(out[i].seasoning));
        strlcpy(out[i].steps, s->valuestring, sizeof(out[i].steps));
    }
    cJSON_Delete(arr);
    free(buf);
    if (ok) {
        recent_add(out[0].title);
        recent_add(out[1].title);
        ESP_LOGI(TAG, "本次菜谱：%s / %s", out[0].title, out[1].title);

        /* 新菜自动入库积累：下次断网也能推荐到这些菜。
         * 已存在则跳过（不覆盖用户手工编辑过的内容）。 */
        const char *meal = (slot == SLOT_BREAKFAST) ? "breakfast" :
                           (slot == SLOT_LUNCH) ? "lunch" :
                           (slot == SLOT_DINNER) ? "dinner" : "any";
        for (int i = 0; i < 2; i++) {
            dish_item_t d;
            memset(&d, 0, sizeof(d));
            strlcpy(d.name, out[i].title, sizeof(d.name));
            strlcpy(d.ing, out[i].ing, sizeof(d.ing));
            strlcpy(d.seasoning, out[i].seasoning, sizeof(d.seasoning));
            strlcpy(d.steps, out[i].steps, sizeof(d.steps));
            strlcpy(d.meal, meal, sizeof(d.meal));
            esp_err_t ae = dish_lib_add(&d);
            if (ae == ESP_OK) {
                ESP_LOGI(TAG, "新菜已存入 TF 卡：%s（库内共 %d 道）",
                         d.name, dish_lib_count());
            }
        }
    }
    return ok;
}

/* 按用户报的食材生成菜谱，并让模型对不能吃的东西幽默调侃一句。
 * 返回 JSON：{"quip":"调侃","dishes":[{name,ingredients,steps},...]} */
static bool llm_recipes_with(const char *ing_text, const struct tm *tm, slot_t slot,
                             display_recipe_t out[2], char *quip, size_t quip_size)
{
    if (quip && quip_size) {
        quip[0] = '\0';
    }
    char *user = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM);
    char *buf = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM);
    if (!user || !buf) {
        free(user);
        free(buf);
        return false;
    }
    snprintf(user, 1024,
             "现在是%d月%d日%s。用户说：%s\n"
             "请只用其中真正能吃的食材，推荐两道家常菜。",
             tm->tm_mon + 1, tm->tm_mday, slot_name(slot), ing_text ? ing_text : "");

    esp_err_t err = llm_generate(
        "你是个幽默风趣的家庭厨师。只输出JSON，不要解释，格式："
        "{\"quip\":\"一句调侃\",\"dishes\":[{\"name\":\"菜名\","
        "\"ingredients\":\"主辅料与用量，顿号分隔，25到35字\","
        "\"seasoning\":\"调料与用量，顿号分隔，15到25字\","
        "\"steps\":\"3步做法，1 2 3编号，每步20到28字写清火候和用量，总长65到85字\"}]}。"
        "食材只写主辅料，盐糖酱油醋油等调味品一律写进seasoning。"
        "规则：1) 用户提到的物品里若有不能吃的（猫、狗、拖鞋、手机等），"
        "在quip里用一句轻松俏皮的话调侃它，语气友好不说教，20到40字；"
        "若全是正常食材，quip就写一句轻松的开场话。"
        "2) dishes恰好2道，只用能吃的食材，可以补常见配料；两道不重复。"
        "3) 绝不把不能吃的东西写进菜里。",
        user, buf, 3072, 800);
    free(user);
    if (err != ESP_OK) {
        free(buf);
        return false;
    }
    char *a = strchr(buf, '{');
    char *b = a ? strrchr(a, '}') : NULL;
    if (!a || !b || b <= a) {
        free(buf);
        return false;
    }
    b[1] = '\0';
    cJSON *root = cJSON_Parse(a);
    free(buf);
    if (!root) {
        return false;
    }
    cJSON *q = cJSON_GetObjectItem(root, "quip");
    if (cJSON_IsString(q) && quip && quip_size) {
        strlcpy(quip, q->valuestring, quip_size);
    }
    cJSON *arr = cJSON_GetObjectItem(root, "dishes");
    bool ok = cJSON_IsArray(arr) && cJSON_GetArraySize(arr) >= 2;
    if (ok) {
        for (int i = 0; i < 2; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            cJSON *n = cJSON_GetObjectItem(it, "name");
            cJSON *g = cJSON_GetObjectItem(it, "ingredients");
            cJSON *se = cJSON_GetObjectItem(it, "seasoning");
            cJSON *st = cJSON_GetObjectItem(it, "steps");
            if (!cJSON_IsString(n) || !cJSON_IsString(g) || !cJSON_IsString(st)) {
                ok = false;
                break;
            }
            strlcpy(out[i].title, n->valuestring, sizeof(out[i].title));
            strlcpy(out[i].ing, g->valuestring, sizeof(out[i].ing));
            strlcpy(out[i].seasoning, cJSON_IsString(se) ? se->valuestring : "",
                    sizeof(out[i].seasoning));
            strlcpy(out[i].steps, st->valuestring, sizeof(out[i].steps));
        }
    }
    cJSON_Delete(root);
    if (ok) {
        recent_add(out[0].title);
        recent_add(out[1].title);
        /* 新菜入库 */
        const char *meal = (slot == SLOT_BREAKFAST) ? "breakfast" :
                           (slot == SLOT_LUNCH) ? "lunch" :
                           (slot == SLOT_DINNER) ? "dinner" : "any";
        for (int i = 0; i < 2; i++) {
            dish_item_t d;
            memset(&d, 0, sizeof(d));
            strlcpy(d.name, out[i].title, sizeof(d.name));
            strlcpy(d.ing, out[i].ing, sizeof(d.ing));
            strlcpy(d.seasoning, out[i].seasoning, sizeof(d.seasoning));
            strlcpy(d.steps, out[i].steps, sizeof(d.steps));
            strlcpy(d.meal, meal, sizeof(d.meal));
            dish_lib_add(&d);
        }
        ESP_LOGI(TAG, "按食材推荐：%s / %s", out[0].title, out[1].title);
    }
    return ok;
}

/* 彩色小标签：圆角色块＋文字（调料黄底黑字，其余白字）。返回标签宽度。 */
static int draw_label(uint8_t *cv, int x, int y, const char *text, uint8_t bg)
{
    epd_text_font(F_SANS);
    const int size = 18, pad = 8, h = 27;
    int w = epd_text_width(text, size) + pad * 2;
    epd_text_rrect(cv, x, y, w, h, 6, bg);
    epd_text_draw(cv, x + pad, y + 4, text, size, bg == YELLOW ? BLACK : WHITE);
    return w;
}

/* 一段内容：标签与首行正文同行（省一行高度），续行回卡片左缘。
 * 返回结束 y。 */
static int draw_section(uint8_t *cv, int tx, int y, int tw,
                        const char *label, uint8_t bg, const char *text, int size)
{
    int lw = draw_label(cv, tx, y + 1, label, bg);
    int gap = 8;
    int line_h = size + 5;
    /* 首行画在标签右侧 */
    const char *p = text;
    int first_w = tw - lw - gap;
    if (p && *p && first_w > size) {
        /* 借用整行换行逻辑：先画首行，再整段续行 */
        char line[512];
        size_t n = 0;
        /* 逐字符量宽找首行断点 */
        const char *q = p;
        while (*q) {
            const unsigned char *u = (const unsigned char *)q;
            int clen = (*u >= 0xF0) ? 4 : (*u >= 0xE0) ? 3 : (*u >= 0xC0) ? 2 : 1;
            if (n + clen >= sizeof(line)) break;
            memcpy(line + n, q, clen);
            line[n + clen] = '\0';
            if (epd_text_width(line, size) > first_w) {
                break;
            }
            n += clen;
            q += clen;
        }
        if (n > 0) {
            line[n] = '\0';
            epd_text_draw(cv, tx + lw + gap, y, line, size, BLACK);
            p += n;
            while (*p == ' ') p++;
        }
    }
    y += line_h;
    if (p && *p) {
        y = epd_text_wrap(cv, tx, y, tw, p, size, BLACK, 5);
    }
    return y + 8;
}

/* 画三段内容（食材/调料/做法），返回结束 y */
static int draw_dish_body(uint8_t *cv, int tx, int y, int tw,
                          const display_recipe_t *r, int size)
{
    y = draw_section(cv, tx, y, tw, "食材", BLUE, r->ing, size);
    if (r->seasoning[0]) {
        y = draw_section(cv, tx, y, tw, "调料", YELLOW, r->seasoning, size);
    }
    y = draw_section(cv, tx, y, tw, "做法", GREEN, r->steps, size);
    return y;
}

/* 卡片内排版：菜名居中，标签与正文同行。
 * force_size>0 时用统一字号（两卡一致）；0=自动降级。 */
static void render_dish_card(uint8_t *cv, int cx, int cy, int cw, int ch,
                             const display_recipe_t *r, int force_size)
{
    epd_text_rframe(cv, cx, cy, cw, ch, 2, 10, BLACK);
    const int tx = cx + 14;
    const int tw = cw - 28;
    const int limit = cy + ch - 8;

    /* 菜名楷体（设计稿中文为楷体），居中，过长降号，细分隔线隔开 */
    epd_text_font(F_KAI);
    int ns = 34;
    while (ns > 24 && epd_text_width(r->title, ns) > tw) {
        ns -= 2;
    }
    int nw = epd_text_width(r->title, ns);
    epd_text_draw(cv, cx + (cw - nw) / 2, cy + 14, r->title, ns, BLACK);
    const int sep_y = cy + 14 + ns + 12;
    epd_text_hline(cv, cx + 20, cx + cw - 20, sep_y, 1, BLACK);
    const int base_y = sep_y + 14;
    const int body_h = cy + ch - 2 - (base_y - 4);

    epd_text_font(F_KAI);
    int size = force_size > 0 ? force_size : 24;
    int end = draw_dish_body(cv, tx, base_y, tw, r, size);
    while (end > limit && size > 18 && force_size == 0) {
        /* 盖掉试画，降字号重试（统一字号模式不再各自降级） */
        epd_text_rect(cv, cx + 2, base_y - 4, cw - 4, body_h, WHITE);
        size -= 2;
        end = draw_dish_body(cv, tx, base_y, tw, r, size);
    }
}

/* 试算某字号下卡片内容结束y（不画到画布：用临时小画布代价高，
 * 这里直接在真画布试画后盖白，与原有降级逻辑一致） */
static int dish_fit_size(uint8_t *cv, int cx, int cy, int cw, int ch,
                         const display_recipe_t *r)
{
    const int tx = cx + 14;
    const int tw = cw - 28;
    const int limit = cy + ch - 8;
    epd_text_font(F_KAI);
    int ns = 34;
    while (ns > 24 && epd_text_width(r->title, ns) > tw) ns -= 2;
    const int sep_y = cy + 14 + ns + 12;
    const int base_y = sep_y + 14;
    const int body_h = cy + ch - 2 - (base_y - 4);
    int size = 24;
    int end = draw_dish_body(cv, tx, base_y, tw, r, size);
    while (end > limit && size > 18) {
        epd_text_rect(cv, cx + 2, base_y - 4, cw - 4, body_h, WHITE);
        size -= 2;
        end = draw_dish_body(cv, tx, base_y, tw, r, size);
    }
    /* 清掉试画内容，留给正式绘制 */
    epd_text_rect(cv, cx + 2, base_y - 4, cw - 4, body_h, WHITE);
    return size;
}

/* ---------- 歌曲推荐页（S1 杂志式：左大封面右信息） ---------- */
static void render_music(uint8_t *cv, const struct tm *tm, const music_rec_t *m)
{
    /* 封面加大到 330x330 居左（底部提示带去掉后空间利用起来） */
    epd_text_frame(cv, 24, 24, 330, 330, 2, BLACK);
    if (m->has_cover) {
        sd_photo_render_cover(music_rec_cover_path(), cv, 26, 26, 326, 326);
    } else {
        epd_text_font(F_KAI);
        epd_text_draw(cv, 135, 175, "暂无封面", 24, BLACK);
    }
    /* 封面下红字日期：40px 无背景，空白区(354~480)垂直居中（沿用M1样式） */
    char date[48];
    snprintf(date, sizeof(date), "%d月%d日 · 星期%s",
             tm->tm_mon + 1, tm->tm_mday, WEEKDAY[tm->tm_wday]);
    epd_text_font(F_KAI);
    int ds = 40;
    int dw = epd_text_width(date, ds);
    while (ds > 26 && dw > 330) {   /* 过长降号保证不超出封面宽度 */
        ds -= 2;
        dw = epd_text_width(date, ds);
    }
    epd_text_draw(cv, 24 + (330 - dw) / 2, 396, date, ds, RED);

    /* 右侧信息（M1定稿字号：歌手30 专辑24 推荐语22），随封面加大右移 */
    const int rx = 382, rw = SCREEN_WIDTH - rx - 28;
    epd_text_rrect(cv, rx, 30, 108, 25, 4, GREEN);
    epd_text_draw_ls(cv, rx + 14, 34, "每日歌曲", 17, WHITE, 3);
    epd_text_font(F_KAI);
    int y = epd_text_wrap(cv, rx, 70, rw, m->title, 34, BLACK, 6);
    /* 歌名下细分隔线（M1定稿） */
    epd_text_hline(cv, rx, SCREEN_WIDTH - 28, y + 2, 1, BLACK);
    y = epd_text_wrap(cv, rx, y + 16, rw, m->artist, 30, BLACK, 4);
    y = epd_text_wrap(cv, rx, y + 6, rw, m->album, 24, BLACK, 4);
    /* 黄条推荐语：22px，下移与专辑拉开间距（不早于 y=280），条高随文字行数 */
    y += 14;
    if (y < 280) {
        y = 280;
    }
    int ry = epd_text_wrap(cv, rx + 16, y, rw - 16, m->reason, 22, BLACK, 6);
    epd_text_rect(cv, rx, y, 4, ry - y - 6 > 30 ? ry - y - 6 : 30, YELLOW);

    /* 页脚提示已去掉：底部空间留给封面与日期 */
    epd_text_font(F_SANS);
    draw_battery_badge_on(cv, false);
    epd_text_font(F_SANS);
}

/* ---------- 照片全屏页：照片铺满＋左下小字日期（不显示电量） ---------- */
static void render_photo(uint8_t *cv, const struct tm *tm, const char *rel)
{
    char path[512];
    snprintf(path, sizeof(path), "/sdcard/%.250s", rel);
    if (sd_photo_render_path(path, cv) != ESP_OK) {
        epd_text_font(F_KAI);
        epd_text_draw(cv, 260, 220, "照片无法解码", 28, BLACK);
    }
    /* 角落信息：白底小条保证可读 */
    char date[48];
    snprintf(date, sizeof(date), "%d月%d日 星期%s",
             tm->tm_mon + 1, tm->tm_mday, WEEKDAY[tm->tm_wday]);
    epd_text_font(F_KAI);
    int w = epd_text_width(date, 16);
    epd_text_rrect(cv, 8, SCREEN_HEIGHT - 30, w + 16, 24, 6, WHITE);
    epd_text_draw(cv, 16, SCREEN_HEIGHT - 26, date, 16, BLACK);
    /* 照片页不显示电量角标（用户要求），其他页面保留 */
    epd_text_font(F_SANS);
}

/* ---------- 二维码页：后台链接，扫码进管理页 ---------- */
static uint8_t *s_qr_canvas;   /* 回调临时画布（PSRAM） */
static void qr_draw_cb(esp_qrcode_handle_t qr)
{
    int n = esp_qrcode_get_size(qr);
    if (!s_qr_canvas || n <= 0) {
        return;
    }
    int scale = 260 / n;
    if (scale < 2) scale = 2;
    int px = n * scale;
    int ox = (SCREEN_WIDTH - px) / 2, oy = 60;
    /* 白底留边（quiet zone） */
    epd_text_rect(s_qr_canvas, ox - 12, oy - 12, px + 24, px + 24, WHITE);
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            if (esp_qrcode_get_module(qr, x, y)) {
                epd_text_rect(s_qr_canvas, ox + x * scale, oy + y * scale,
                              scale, scale, BLACK);
            }
        }
    }
}

static void render_qr(uint8_t *cv)
{
    char ip[24] = "0.0.0.0";   /* 未联网时的占位，联网后自动取真实 IP */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
    }
    char url[64];
    snprintf(url, sizeof(url), "http://%s", ip);
    epd_text_font(F_KAI);
    epd_text_draw(cv, 250, 16, "扫码进入后台", 30, BLACK);
    s_qr_canvas = cv;
    esp_qrcode_config_t cfg = {
        .display_func = qr_draw_cb,
        .max_qrcode_version = 10,
        .qrcode_ecc_level = ESP_QRCODE_ECC_MED,
    };
    if (esp_qrcode_generate(&cfg, url) != ESP_OK) {
        epd_text_draw(cv, 220, 180, "二维码生成失败", 24, BLACK);
    }
    s_qr_canvas = NULL;
    int uw = epd_text_width(url, 26);
    epd_text_draw(cv, (SCREEN_WIDTH - uw) / 2, 360, url, 26, RED);
    const char *tip = "手机与设备连同一 Wi-Fi · 30秒后自动返回";
    int tw = epd_text_width(tip, 18);
    epd_text_draw(cv, (SCREEN_WIDTH - tw) / 2, 404, tip, 18, BLACK);
    epd_text_font(F_SANS);
}

static void render_recipes(uint8_t *cv, const struct tm *tm, slot_t slot,
                           const display_recipe_t r[2], bool from_llm)
{
    (void)slot;
    /* 方案A：绿色顶栏，仅日期（无"XX推荐"标题） */
    epd_text_rect(cv, 0, 0, SCREEN_WIDTH, 54, GREEN);
    char head[64];
    snprintf(head, sizeof(head), "%d月%d日 星期%s",
             tm->tm_mon + 1, tm->tm_mday, WEEKDAY[tm->tm_wday]);
    epd_text_font(F_KAI);
    epd_text_draw(cv, 22, 4, head, 43, WHITE);

    /* 双卡片并排：底部提示带已去掉，卡片加高到距屏底10px */
    const int top = 64, bottom = SCREEN_HEIGHT - 10;
    const int gap = 14, mx = 16;
    const int cw = (SCREEN_WIDTH - mx * 2 - gap) / 2;
    const int ch = bottom - top;
    /* 两卡统一字号：分别试算取最小，避免左右排版不一致 */
    int s0 = dish_fit_size(cv, mx, top, cw, ch, &r[0]);
    int s1 = dish_fit_size(cv, mx + cw + gap, top, cw, ch, &r[1]);
    int uni = s0 < s1 ? s0 : s1;
    render_dish_card(cv, mx, top, cw, ch, &r[0], uni);
    render_dish_card(cv, mx + cw + gap, top, cw, ch, &r[1], uni);

    /* 页脚提示已去掉：空间全部留给卡片，电量仍在顶栏 */
    draw_battery_badge_on(cv, true);
}

/* ---------- 调度任务 ---------- */

static void show_canvas_and_sleep(uint8_t *cv)
{
    /* 距上次刷屏可能已久，先重新初始化面板再写帧，避免 BUSY 超时 */
    screen_driver_reinit();
    esp_err_t err = screen_driver_show_canvas(cv);
    ESP_LOGI(TAG, "内容刷屏结果: %s", esp_err_to_name(err));
    free(cv);
}

/* 开机照片流程是否已完成（由 epd_photo_task 结束时置位） */
static volatile bool s_photo_done = false;

/* 外部请求：立即显示某餐菜谱 */
static volatile int s_req_meal = 0;          /* display_meal_t，0=无 */
static volatile bool s_req_quote = false;    /* 后台预览日历页 */
static portMUX_TYPE s_req_mux = portMUX_INITIALIZER_UNLOCKED;

static int s_quote_offset = 0;   /* 双击换名言偏移 */

/* 后台选定的照片（相对路径，NVS 持久化） */
static char s_photo_sel[64] = "";
static volatile bool s_photo_dirty = false;  /* 选择变化，空闲时立即重刷 */

static void photo_sel_load(void)
{
    nvs_handle_t h;
    if (nvs_open("assistant", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_photo_sel);
        nvs_get_str(h, "photo_sel", s_photo_sel, &len);
        nvs_close(h);
    }
}

esp_err_t display_content_set_photo(const char *name)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("assistant", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "photo_sel", name ? name : "");
    nvs_commit(h);
    nvs_close(h);
    portENTER_CRITICAL(&s_req_mux);
    strlcpy(s_photo_sel, name ? name : "", sizeof(s_photo_sel));
    s_photo_dirty = true;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

const char *display_content_get_photo(void)
{
    return s_photo_sel;
}

/* 后台预览：立即渲染当前空闲内容（名言/歌曲/照片） */
static volatile bool s_req_idle_preview = false;
esp_err_t display_content_preview_idle(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_idle_preview = true;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

/* 屏幕测试模式：-2=无请求，-1=退出测试，其余=全屏纯色色值 */
static volatile int s_req_test_color = -2;
static int s_test_color = -1;    /* 当前测试色，-1=不在测试模式（仅调度任务读写） */
static int last_test_shown = -1; /* 已刷屏的测试色，同色不重复刷 */

esp_err_t display_content_test_color(int color_code)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_test_color = color_code;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

/* 电源键双击：换当前内容；长按：二维码页 */
static volatile bool s_req_next = false;
static volatile bool s_req_qr = false;

esp_err_t display_content_next(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_next = true;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

esp_err_t display_content_show_qr(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_qr = true;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

/* 推送缓存：语音路径已生成好的菜谱 */
static display_recipe_t *s_push;   /* PSRAM */
static volatile bool s_push_valid = false;
static volatile bool s_push_llm = false;

/* 当前屏幕正在显示的菜谱（饭点语音问菜谱时直接播报这份） */
static display_recipe_t *s_shown;  /* PSRAM */
static volatile bool s_shown_valid = false;
static int s_shown_slot = -1;

/* 请求保持：显示后直到真实时段变化才恢复调度。
 * s_hold_slot 记录"请求发起时的真实时段"，只有真实时段离开它才释放。
 * （旧实现拿请求餐别与真实时段比较，非饭点请求会立刻被释放→菜谱秒变日历） */
static int s_hold_meal = 0;
static int s_hold_slot = -1;
static int64_t s_hold_until_us = 0;   /* 非饭点请求：保持 2 小时 */
#define HOLD_MS (2 * 60 * 60 * 1000LL)

void display_content_photo_done(void)
{
    s_photo_done = true;
}

/* 大缓冲放 PSRAM，避免切碎内部 RAM 导致 TLS 建连失败。
 * 必须在启动任务前分配：内容任务开头要等照片刷完（最长120秒），
 * 期间若语音推送菜谱，旧代码会往空指针 memcpy 导致失败/崩溃。 */
static esp_err_t alloc_buffers(void)
{
    if (s_push && s_shown && s_recent) {
        return ESP_OK;
    }
    s_push = heap_caps_calloc(2, sizeof(display_recipe_t), MALLOC_CAP_SPIRAM);
    s_shown = heap_caps_calloc(2, sizeof(display_recipe_t), MALLOC_CAP_SPIRAM);
    s_recent = heap_caps_calloc(RECENT_MAX, 48, MALLOC_CAP_SPIRAM);
    if (!s_push || !s_shown || !s_recent) {
        ESP_LOGE(TAG, "PSRAM 分配失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ---------- 当前菜谱持久化：重启后同一天同一饭点恢复，不重新生成 ---------- */
#define SHOWN_BLOB_VER 1
typedef struct {
    int ver;
    int yday;
    int slot;
    int from_llm;
    display_recipe_t r[2];
} shown_blob_t;

static void shown_save(const display_recipe_t r[2], int slot, int from_llm, int yday)
{
    static shown_blob_t blob;   /* 静态避免大栈占用 */
    blob.ver = SHOWN_BLOB_VER;
    blob.yday = yday;
    blob.slot = slot;
    blob.from_llm = from_llm;
    memcpy(blob.r, r, sizeof(blob.r));
    nvs_handle_t h;
    if (nvs_open("assistant", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "shown_rec", &blob, sizeof(blob));
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool shown_load(display_recipe_t r[2], int *slot, int *from_llm, int *yday)
{
    static shown_blob_t blob;
    size_t len = sizeof(blob);
    nvs_handle_t h;
    if (nvs_open("assistant", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_blob(h, "shown_rec", &blob, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(blob) || blob.ver != SHOWN_BLOB_VER) {
        return false;
    }
    memcpy(r, blob.r, sizeof(blob.r));
    *slot = blob.slot;
    *from_llm = blob.from_llm;
    *yday = blob.yday;
    return true;
}

static void content_task(void *arg)
{
    if (alloc_buffers() != ESP_OK) {
        vTaskDelete(NULL);
        return;
    }
    /* 等开机照片刷屏结束，避免两个任务抢 SPI/面板 */
    for (int i = 0; i < 120 && !s_photo_done; i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    if (epd_text_init() != ESP_OK) {
        vTaskDelete(NULL);
        return;
    }

    photo_sel_load();
    slot_t last_slot = (slot_t)-1;
    int last_yday = -1;
    int last_cfg = -1;          /* idle_mode*4+screen_mode 组合 */
    int64_t qr_until_us = 0;    /* 二维码页显示截止时间 */
    bool qr_shown = false;
    bool have_recipe = false;   /* 菜谱模式：是否已有可显示的菜谱 */
    display_recipe_t kept[2];   /* 菜谱模式非饭点保持的上一顿 */
    slot_t kept_slot = SLOT_LUNCH;
    bool kept_llm = false;

    while (true) {
        time_t now = time(NULL);
        if (now < 1700000000) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        struct tm tm;
        localtime_r(&now, &tm);
        slot_t slot = slot_of(&tm);
        const app_cfg_t *cfg = cfg_get();
        int smode = cfg->screen_mode;
        int imode = cfg->idle_mode;

        /* 取请求 */
        bool req_next = false, req_qr = false, req_quote = false,
             idle_preview = false, dirty = false;
        int req = 0;
        int req_test = -2;
        display_recipe_t pushed[2];
        bool pushed_llm = false, have_push = false;
        portENTER_CRITICAL(&s_req_mux);
        req_test = s_req_test_color; s_req_test_color = -2;
        req_next = s_req_next;       s_req_next = false;
        req_qr = s_req_qr;           s_req_qr = false;
        req_quote = s_req_quote;     s_req_quote = false;
        idle_preview = s_req_idle_preview; s_req_idle_preview = false;
        dirty = s_photo_dirty;       s_photo_dirty = false;
        req = s_req_meal;            s_req_meal = 0;
        if (req && s_push_valid) {
            memcpy(pushed, s_push, sizeof(display_recipe_t) * 2);
            pushed_llm = s_push_llm;
            have_push = true;
            s_push_valid = false;
        }
        portEXIT_CRITICAL(&s_req_mux);

        /* 屏幕测试模式：全屏纯色，检查坏点/色准。
         * 保持到用户退出（-1）；期间双击=切换到下一种颜色，方便逐色检查。 */
        if (req_test != -2) {
            if (req_test == -1) {
                s_test_color = -1;
                last_test_shown = -1;
                last_slot = (slot_t)-1;   /* 退出后重刷正常内容 */
                ESP_LOGI(TAG, "退出屏幕测试模式");
            } else {
                s_test_color = req_test;
            }
        }
        if (s_test_color >= 0 && req_next) {
            /* 双击轮播下一种颜色 */
            static const int SEQ[] = {BLACK, WHITE, YELLOW, RED, BLUE, GREEN};
            int i = 0;
            for (int k = 0; k < 6; k++) if (SEQ[k] == s_test_color) { i = k; break; }
            s_test_color = SEQ[(i + 1) % 6];
            req_next = false;
        }
        if (s_test_color >= 0) {
            if (s_test_color != last_test_shown) {
                uint8_t *cv = new_canvas();
                if (cv) {
                    memset(cv, (uint8_t)s_test_color, SCREEN_WIDTH * SCREEN_HEIGHT);
                    ESP_LOGI(TAG, "屏幕测试：纯色 0x%X", s_test_color);
                    show_canvas_and_sleep(cv);
                    last_test_shown = s_test_color;
                }
            }
            /* 测试期间吞掉其他请求（菜谱推送/预览等），退出后正常处理 */
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* 二维码页期间：任意按键请求立即返回；30秒自动返回 */
        if (qr_shown) {
            bool leave = req_next || req_qr || req_quote || req || idle_preview ||
                         esp_timer_get_time() > qr_until_us;
            if (!leave) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            qr_shown = false;
            last_slot = (slot_t)-1;   /* 返回后重刷原内容 */
            if (req_next || req_qr) {
                req_next = false; req_qr = false;   /* 返回即消费，不再叠加动作 */
            }
            ESP_LOGI(TAG, "二维码页返回");
        }

        /* 长按：显示二维码页 */
        if (req_qr) {
            uint8_t *cv = new_canvas();
            if (cv) {
                render_qr(cv);
                show_canvas_and_sleep(cv);
            }
            qr_shown = true;
            qr_until_us = esp_timer_get_time() + 30LL * 1000 * 1000;
            continue;
        }

        /* 配置变化：立即重刷 */
        int cfg_key = imode * 4 + smode;
        if (cfg_key != last_cfg || dirty) {
            last_cfg = cfg_key;
            last_slot = (slot_t)-1;
        }

        /* 双击：换当前内容 */
        if (req_next) {
            uint8_t *cv = new_canvas();
            if (cv) {
                bool showing_recipe =
                    (smode == SCREEN_MODE_RECIPE) ||
                    (smode == SCREEN_MODE_MIXED && slot != SLOT_QUOTE && !s_hold_meal);
                if (smode == SCREEN_MODE_PHOTO) {
                    /* 换下一张照片 */
                    static char names[32][64];
                    int n = sd_photo_list(names, 32);
                    if (n > 0) {
                        int cur = 0;
                        for (int i = 0; i < n; i++) {
                            if (strcmp(names[i], s_photo_sel) == 0) { cur = i; break; }
                        }
                        const char *next = names[(cur + 1) % n];
                        display_content_set_photo(next);
                        render_photo(cv, &tm, next);
                    } else {
                        render_quote(cv, &tm);
                    }
                } else if (showing_recipe || s_hold_meal) {
                    /* 换菜谱：重新生成两道 */
                    slot_t rs = (slot != SLOT_QUOTE) ? slot : meal_to_slot((display_meal_t)imode + 1);
                    if (s_hold_meal) rs = meal_to_slot((display_meal_t)s_hold_meal);
                    if (smode == SCREEN_MODE_RECIPE && slot == SLOT_QUOTE && have_recipe) {
                        rs = kept_slot;
                    }
                    display_recipe_t r[2];
                    bool ok = false;
                    if (wifi_sta_connected()) ok = llm_recipes(&tm, rs, r);
                    if (!ok) fallback_recipes(&tm, rs, r);
                    render_recipes(cv, &tm, rs, r, ok);
                    memcpy(s_shown, r, sizeof(display_recipe_t) * 2);
                    s_shown_slot = (int)rs;
                    s_shown_valid = true;
                    memcpy(kept, r, sizeof(kept));
                    kept_slot = rs; kept_llm = ok; have_recipe = true;
                    shown_save(r, (int)rs, ok, tm.tm_yday);
                    if (s_hold_meal && slot == SLOT_QUOTE) {
                        s_hold_until_us = esp_timer_get_time() + HOLD_MS * 1000;
                    }
                } else if (imode == IDLE_MODE_MUSIC && smode != SCREEN_MODE_RECIPE) {
                    /* 换一首歌 */
                    music_rec_t m;
                    if (music_rec_next(&m) == ESP_OK) {
                        render_music(cv, &tm, &m);
                    } else {
                        render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                    }
                } else {
                    /* 换名言 */
                    s_quote_offset++;
                    render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                }
                show_canvas_and_sleep(cv);
            }
            last_slot = slot;
            last_yday = tm.tm_yday;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        /* 后台预览空闲内容 */
        if (idle_preview) {
            uint8_t *cv = new_canvas();
            if (cv) {
                if (imode == IDLE_MODE_MUSIC) {
                    music_rec_t m;
                    if (music_rec_get(&m) == ESP_OK) render_music(cv, &tm, &m);
                    else render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                } else if (imode == IDLE_MODE_PHOTO && s_photo_sel[0]) {
                    render_photo(cv, &tm, s_photo_sel);
                } else {
                    render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                }
                show_canvas_and_sleep(cv);
            }
            last_slot = slot;
            last_yday = tm.tm_yday;
            vTaskDelay(pdMS_TO_TICKS(20000));
            continue;
        }

        /* 后台预览日历 */
        if (req_quote) {
            ESP_LOGI(TAG, "响应请求：预览日历页");
            uint8_t *cv = new_canvas();
            if (cv) {
                render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                show_canvas_and_sleep(cv);
                s_shown_valid = false;
            }
            s_hold_meal = 0;
            s_hold_until_us = 0;
            last_slot = slot;
            last_yday = tm.tm_yday;
            vTaskDelay(pdMS_TO_TICKS(20000));
            continue;
        }

        /* 语音/后台菜谱请求 */
        if (req) {
            slot_t rs = meal_to_slot((display_meal_t)req);
            ESP_LOGI(TAG, "响应请求：显示%s菜谱", slot_name(rs));
            display_recipe_t r[2];
            bool ok;
            if (have_push) {
                memcpy(r, pushed, sizeof(display_recipe_t) * 2);
                ok = pushed_llm;
            } else {
                ok = false;
                if (wifi_sta_connected()) ok = llm_recipes(&tm, rs, r);
                if (!ok) fallback_recipes(&tm, rs, r);
            }
            uint8_t *cv = new_canvas();
            if (cv) {
                render_recipes(cv, &tm, rs, r, ok);
                show_canvas_and_sleep(cv);
                memcpy(s_shown, r, sizeof(display_recipe_t) * 2);
                s_shown_slot = (int)rs;
                s_shown_valid = true;
                memcpy(kept, r, sizeof(kept));
                kept_slot = rs; kept_llm = ok; have_recipe = true;
                shown_save(r, (int)rs, ok, tm.tm_yday);
            }
            /* 菜谱模式：请求的菜谱一直保留到下一饭点 */
            if (smode == SCREEN_MODE_RECIPE) {
                s_hold_meal = 0;
                s_hold_until_us = 0;
            } else {
                s_hold_meal = req;
                s_hold_slot = (int)slot;
                s_hold_until_us = (slot == SLOT_QUOTE)
                                  ? esp_timer_get_time() + HOLD_MS * 1000 : 0;
            }
            last_slot = slot;
            last_yday = tm.tm_yday;
            vTaskDelay(pdMS_TO_TICKS(20000));
            continue;
        }

        /* 混合模式请求保持：时段离开/超时恢复 */
        if (s_hold_meal && smode == SCREEN_MODE_MIXED) {
            bool expired = (s_hold_until_us && esp_timer_get_time() > s_hold_until_us);
            if (expired || (int)slot != s_hold_slot || tm.tm_yday != last_yday) {
                ESP_LOGI(TAG, "%s，恢复自动调度", expired ? "菜谱保持2小时到期" : "时段变化");
                s_hold_meal = 0;
                s_hold_until_us = 0;
                s_shown_valid = false;
                last_slot = (slot_t)-1;
            } else {
                vTaskDelay(pdMS_TO_TICKS(20000));
                continue;
            }
        }

        /* 自动调度：按总模式决定内容 */
        if (slot != last_slot || tm.tm_yday != last_yday) {
            bool want_recipe;
            switch (smode) {
            case SCREEN_MODE_RECIPE:
                want_recipe = true;   /* 始终菜谱 */
                break;
            case SCREEN_MODE_CALENDAR:
                want_recipe = false;  /* 始终日历 */
                break;
            case SCREEN_MODE_PHOTO:
                want_recipe = false;
                break;
            default:                  /* 混合 */
                want_recipe = (slot != SLOT_QUOTE);
                break;
            }
            ESP_LOGI(TAG, "切换屏幕内容：模式%d %s", smode,
                     want_recipe ? slot_name(slot == SLOT_QUOTE ? kept_slot : slot) : "日历/照片");
            uint8_t *cv = new_canvas();
            if (cv) {
                if (smode == SCREEN_MODE_PHOTO) {
                    s_shown_valid = false;
                    if (s_photo_sel[0]) {
                        render_photo(cv, &tm, s_photo_sel);
                    } else {
                        /* 未选照片：自动选第一张 */
                        static char names[32][64];
                        int n = sd_photo_list(names, 32);
                        if (n > 0) {
                            display_content_set_photo(names[0]);
                            render_photo(cv, &tm, names[0]);
                        } else {
                            render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                        }
                    }
                } else if (want_recipe) {
                    if (smode == SCREEN_MODE_RECIPE && slot == SLOT_QUOTE && have_recipe) {
                        /* 非饭点：保持上一顿 */
                        render_recipes(cv, &tm, kept_slot, kept, kept_llm);
                        memcpy(s_shown, kept, sizeof(kept));
                        s_shown_slot = (int)kept_slot;
                        s_shown_valid = true;
                    } else {
                        slot_t rs = (slot != SLOT_QUOTE) ? slot : SLOT_LUNCH;
                        display_recipe_t r[2];
                        bool ok = false;
                        /* 重启恢复：同一天且饭点匹配（菜谱模式任意时段）直接用上次结果 */
                        int sv_slot = -1, sv_llm = 0, sv_yday = -1;
                        bool restored = false;
                        if (shown_load(r, &sv_slot, &sv_llm, &sv_yday) &&
                            sv_yday == tm.tm_yday &&
                            (smode == SCREEN_MODE_RECIPE || sv_slot == (int)rs)) {
                            ok = sv_llm;
                            restored = true;
                            if (smode == SCREEN_MODE_RECIPE) {
                                rs = (slot_t)sv_slot;
                            }
                            ESP_LOGI(TAG, "恢复重启前菜谱：%s / %s", r[0].title, r[1].title);
                        }
                        if (!restored) {
                            if (wifi_sta_connected()) ok = llm_recipes(&tm, rs, r);
                            if (!ok) fallback_recipes(&tm, rs, r);
                        }
                        render_recipes(cv, &tm, rs, r, ok);
                        memcpy(s_shown, r, sizeof(display_recipe_t) * 2);
                        s_shown_slot = (int)rs;
                        s_shown_valid = true;
                        memcpy(kept, r, sizeof(kept));
                        kept_slot = rs; kept_llm = ok; have_recipe = true;
                        shown_save(r, (int)rs, ok, tm.tm_yday);
                    }
                } else {
                    s_shown_valid = false;
                    if (imode == IDLE_MODE_MUSIC) {
                        music_rec_t m;
                        if (wifi_sta_connected() && music_rec_get(&m) == ESP_OK) {
                            render_music(cv, &tm, &m);
                        } else {
                            render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                        }
                    } else if (imode == IDLE_MODE_PHOTO && smode == SCREEN_MODE_MIXED &&
                               s_photo_sel[0]) {
                        render_photo(cv, &tm, s_photo_sel);
                    } else {
                        render_quote_idx(cv, &tm, tm.tm_yday + s_quote_offset);
                    }
                }
                show_canvas_and_sleep(cv);
            }
            last_slot = slot;
            last_yday = tm.tm_yday;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));   /* 2秒轮询：双击/二维码响应更快 */
    }
}

esp_err_t display_content_start(void)
{
    /* 先分配，保证任何早到的语音推送都有缓冲可写 */
    if (alloc_buffers() != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }
    /* 歌曲页路径含 JPEG 封面解码，16KB 实测栈溢出重启；
     * 32KB 又可能超出内部 RAM 最大连续块（实测 31744）导致创建失败。
     * 24KB 起步，失败逐级降并告警（16KB 时歌曲页有溢出风险，日志可见）。 */
    const int stacks[] = {24576, 20480, 16384};
    for (int i = 0; i < 3; i++) {
        BaseType_t ok = xTaskCreate(content_task, "disp_content", stacks[i], NULL, 2, NULL);
        if (ok == pdPASS) {
            if (i > 0) {
                ESP_LOGW(TAG, "内容任务栈降为 %d（内存紧张）", stacks[i]);
            }
            return ESP_OK;
        }
        ESP_LOGW(TAG, "内容任务栈 %d 分配失败，降级重试", stacks[i]);
    }
    ESP_LOGE(TAG, "内容任务创建失败：内部RAM不足");
    return ESP_ERR_NO_MEM;
}

/* ---------- 对外接口 ---------- */

esp_err_t display_content_make_recipes(display_meal_t meal, display_recipe_t out[2],
                                       bool *from_llm)
{
    time_t now = time(NULL);
    struct tm tm;
    if (now > 1700000000) {
        localtime_r(&now, &tm);
    } else {
        memset(&tm, 0, sizeof(tm));
        tm.tm_yday = 1;
    }
    slot_t slot = meal_to_slot(meal);
    bool ok = false;
    if (wifi_sta_connected()) {
        ok = llm_recipes(&tm, slot, out);
    }
    if (!ok) {
        fallback_recipes(&tm, slot, out);
    }
    if (from_llm) {
        *from_llm = ok;
    }
    return ESP_OK;
}

esp_err_t display_content_request_recipes(display_meal_t meal)
{
    portENTER_CRITICAL(&s_req_mux);
    s_push_valid = false;
    s_req_meal = (int)meal;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

esp_err_t display_content_request_quote(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_quote = true;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

esp_err_t display_content_push_recipes(display_meal_t meal,
                                       const display_recipe_t r[2], bool from_llm)
{
    if (!s_push || !r) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_req_mux);
    memcpy(s_push, r, sizeof(display_recipe_t) * 2);
    s_push_llm = from_llm;
    s_push_valid = true;
    s_req_meal = (int)meal;
    portEXIT_CRITICAL(&s_req_mux);
    return ESP_OK;
}

bool display_content_get_shown(display_recipe_t out[2])
{
    if (!s_shown_valid || !out || !s_shown) {
        return false;
    }
    memcpy(out, s_shown, sizeof(display_recipe_t) * 2);
    return true;
}

bool display_content_in_mealtime(void)
{
    time_t now = time(NULL);
    if (now < 1700000000) {
        return false;
    }
    struct tm tm;
    localtime_r(&now, &tm);
    return slot_of(&tm) != SLOT_QUOTE;
}

esp_err_t display_content_make_recipes_with(const char *ingredients_text,
                                            display_meal_t meal,
                                            display_recipe_t out[2],
                                            bool *from_llm,
                                            char *quip, size_t quip_size)
{
    time_t now = time(NULL);
    struct tm tm;
    if (now > 1700000000) {
        localtime_r(&now, &tm);
    } else {
        memset(&tm, 0, sizeof(tm));
        tm.tm_yday = 1;
    }
    slot_t slot = meal_to_slot(meal);
    bool ok = false;
    if (wifi_sta_connected() && ingredients_text && ingredients_text[0]) {
        ok = llm_recipes_with(ingredients_text, &tm, slot, out, quip, quip_size);
    }
    if (!ok) {
        if (quip && quip_size) {
            quip[0] = '\0';
        }
        if (wifi_sta_connected()) {
            ok = llm_recipes(&tm, slot, out);
        }
        if (!ok) {
            fallback_recipes(&tm, slot, out);
        }
    }
    if (from_llm) {
        *from_llm = ok;
    }
    return ESP_OK;
}
