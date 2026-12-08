#pragma once

#include "esp_err.h"
#include <stdbool.h>

/* 屏幕内容调度（独立任务，不影响语音）：
 * - 开机先显示 TF 卡照片（保留原行为）
 * - 之后按时段切换：
 *   饭点（早7-9 / 午12-13:30 / 晚18-19:30）→ 两道菜推荐（大模型生成，内置兜底）
 *   其余时间 → 英语名言日历
 * - 时段边界或日期变化时自动重刷；刷屏期间语音照常。
 * 启动本任务（内部创建低优先级任务）。 */
esp_err_t display_content_start(void);

/* 开机照片流程结束时调用，内容调度此后才开始刷屏 */
void display_content_photo_done(void);

/* 餐别 */
typedef enum {
    DISPLAY_MEAL_BREAKFAST = 1,
    DISPLAY_MEAL_LUNCH,
    DISPLAY_MEAL_DINNER,
} display_meal_t;

/* 一道菜（供语音播报菜名） */
typedef struct {
    char title[48];
    char ing[200];
    char seasoning[120];   /* 调料，与食材分开 */
    char steps[420];
} display_recipe_t;

/* 生成两道菜（大模型优先，失败用内置兜底）。可在主任务调用。
 * from_llm 返回是否来自大模型。 */
esp_err_t display_content_make_recipes(display_meal_t meal, display_recipe_t out[2],
                                       bool *from_llm);

/* 按用户报的食材推荐两道菜。
 * ingredients_text：用户原话（如"冰箱里有土豆、西兰花、还有猫"）。
 * quip：模型对非食材物品的幽默调侃（可为空串），供语音先说这句。
 * 无可用食材或失败时退回普通推荐。 */
esp_err_t display_content_make_recipes_with(const char *ingredients_text,
                                            display_meal_t meal,
                                            display_recipe_t out[2],
                                            bool *from_llm,
                                            char *quip, size_t quip_size);

/* 请求屏幕立即显示指定餐别菜谱（内容任务自行生成）。
 * 显示后保持到真实时段变化或跨天。 */
esp_err_t display_content_request_recipes(display_meal_t meal);

/* 请求屏幕立即显示日历页（后台预览用），之后照常自动调度 */
esp_err_t display_content_request_quote(void);

/* 后台选定空闲照片（相对卡根路径，NVS 持久化，空闲时立即生效） */
esp_err_t display_content_set_photo(const char *name);
const char *display_content_get_photo(void);

/* 后台预览当前空闲内容（名言/歌曲/照片），立即渲染一次 */
esp_err_t display_content_preview_idle(void);

/* 屏幕测试模式：全屏显示纯色（检查坏点与色准）。
 * color_code：0x0黑 0x1白 0x2黄 0x3红 0x5蓝 0x6绿；-1=退出测试恢复正常内容。
 * 进入后保持纯色，直到再次调用切换颜色或退出。 */
esp_err_t display_content_test_color(int color_code);

/* 电源键双击：切换当前屏幕内容（菜谱/名言/歌曲/照片） */
esp_err_t display_content_next(void);

/* 电源键长按：显示后台二维码页（30秒自动返回） */
esp_err_t display_content_show_qr(void);

/* 推送已生成的菜谱立即显示（语音路径用，避免重复生成）。 */
esp_err_t display_content_push_recipes(display_meal_t meal,
                                       const display_recipe_t r[2], bool from_llm);

/* 当前屏幕正在显示的菜谱（仅饭点/保持期内有效）。
 * 返回 false 表示屏幕当前是日历，没有菜谱可播报。 */
bool display_content_get_shown(display_recipe_t out[2]);

/* 当前是否处于饭点（11-13 / 17-19） */
bool display_content_in_mealtime(void);
