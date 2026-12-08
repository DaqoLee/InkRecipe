#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* TF 卡菜谱库：/sdcard/dishes.json
 *
 * 结构：{"dishes":[{"name":"菜名","ing":"食材","steps":"做法","meal":"any"}, ...]}
 * meal 取值：any / breakfast / lunch / dinner（用于按餐别筛选）
 *
 * - 首次运行若文件不存在，自动写入内置 10 道家常菜作为起始库
 * - 卡不可用时退回固件内置库（只读），保证断网兜底仍可用
 * - 后台可增删改，改动立即写卡，下次推荐即生效
 */

#define DISH_NAME_MAX  48
#define DISH_ING_MAX   200
#define DISH_SEASON_MAX 120
#define DISH_STEPS_MAX 420
#define DISH_MEAL_MAX  12
#define DISH_LIB_MAX   500

typedef struct {
    char name[DISH_NAME_MAX];
    char ing[DISH_ING_MAX];
    char seasoning[DISH_SEASON_MAX];   /* 调料，与食材分开 */
    char steps[DISH_STEPS_MAX];
    char meal[DISH_MEAL_MAX];
} dish_item_t;

/* 载入菜谱库（卡优先，失败用内置）。可重复调用以刷新。 */
esp_err_t dish_lib_load(void);

/* 当前条目数与只读标志（卡不可用时为只读） */
int dish_lib_count(void);
bool dish_lib_readonly(void);

/* 取第 idx 条（越界返回 false） */
bool dish_lib_get(int idx, dish_item_t *out);

/* 增/改/删。成功即写回卡。name 为唯一键。 */
esp_err_t dish_lib_add(const dish_item_t *in);
esp_err_t dish_lib_update(const char *orig_name, const dish_item_t *in);
esp_err_t dish_lib_remove(const char *name);

/* 恢复内置 10 道（覆盖卡上库） */
esp_err_t dish_lib_reset(void);

/* 序列化为 JSON 字符串（调用者 free）。供后台读取。 */
char *dish_lib_to_json(void);