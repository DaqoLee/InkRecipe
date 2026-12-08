/*
 * TF 卡菜谱库：/sdcard/dishes.json
 * 卡可用时以卡为准（后台可增删改）；卡不可用时用固件内置库只读兜底。
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "dish_lib.h"

static const char *TAG = "dish";
#define LIB_PATH "/sdcard/dishes.json"

static const dish_item_t BUILTIN[] = {
    {"番茄炒蛋", "番茄2个、鸡蛋3个、小葱1根", "盐、糖少许、食用油",
     "1 鸡蛋加盐打散，热油炒至凝固盛出。2 番茄切块下锅炒出汁，加少许糖。3 倒回鸡蛋翻匀，撒葱花出锅。", "any"},
    {"宫保鸡丁", "鸡胸肉250g、花生米50g、干辣椒、花椒、葱姜蒜", "生抽、醋、糖各1勺、淀粉",
     "1 鸡肉切丁用生抽淀粉腌10分钟。2 调汁：生抽醋糖各1勺。3 爆香辣椒花椒，滑炒鸡丁，倒汁收浓，拌入花生。", "any"},
    {"青椒土豆丝", "土豆2个、青椒1个、干辣椒2个", "盐、白醋几滴、食用油",
     "1 土豆切细丝泡水去淀粉。2 热油爆香干辣椒，下土豆丝大火快炒。3 加青椒丝、盐、几滴白醋，断生即出锅。", "any"},
    {"可乐鸡翅", "鸡翅中8个、可乐1罐、姜3片", "生抽2勺、老抽半勺",
     "1 鸡翅划刀焯水。2 少油煎至两面金黄。3 加可乐生抽老抽姜片，中小火焖15分钟，大火收汁。", "any"},
    {"蒜蓉西兰花", "西兰花1颗、蒜4瓣", "盐、蚝油1勺、食用油",
     "1 西兰花掰小朵盐水浸泡后焯水1分钟。2 热油爆香蒜末。3 下西兰花翻炒，加蚝油和盐炒匀。", "any"},
    {"红烧豆腐", "老豆腐1块、葱姜", "生抽2勺、老抽半勺、糖少许",
     "1 豆腐切厚片煎至两面金黄。2 加生抽老抽糖和半碗水。3 中小火焖5分钟收汁，撒葱花。", "any"},
    {"紫菜蛋花汤", "紫菜1小把、鸡蛋2个、虾皮少许", "香油、盐",
     "1 水烧开下紫菜虾皮煮2分钟。2 淋入蛋液搅出蛋花。3 加盐滴香油即成。", "any"},
    {"清炒时蔬", "当季绿叶菜400g、蒜2瓣", "盐、食用油",
     "1 菜洗净沥干。2 热油爆蒜，大火下菜快炒。3 变软加盐立即出锅，保持脆嫩。", "any"},
    {"糖醋里脊", "猪里脊300g", "淀粉、番茄酱3勺、糖2勺、醋2勺",
     "1 里脊切条裹淀粉糊炸至金黄。2 番茄酱糖醋调汁煮开。3 倒入肉条翻匀挂汁。", "any"},
    {"冬瓜排骨汤", "排骨400g、冬瓜300g、姜3片、枸杞少许", "盐",
     "1 排骨焯水后加姜片炖40分钟。2 下冬瓜块再炖15分钟。3 加盐枸杞煮2分钟。", "any"},
};

#define N_BUILTIN (int)(sizeof(BUILTIN)/sizeof(BUILTIN[0]))

static dish_item_t *s_items;      /* PSRAM */
static int s_count = 0;
static bool s_readonly = true;
static bool s_loaded = false;
static SemaphoreHandle_t s_lock;

static void copy_builtin(void)
{
    s_count = N_BUILTIN;
    for (int i = 0; i < N_BUILTIN; i++) {
        s_items[i] = BUILTIN[i];
    }
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    char *buf = heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, sz, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

/* 写回卡；成功返回 ESP_OK */
static esp_err_t save_to_card(void)
{
    if (s_readonly) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "dishes");
    for (int i = 0; i < s_count; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", s_items[i].name);
        cJSON_AddStringToObject(it, "ing", s_items[i].ing);
        cJSON_AddStringToObject(it, "seasoning", s_items[i].seasoning);
        cJSON_AddStringToObject(it, "steps", s_items[i].steps);
        cJSON_AddStringToObject(it, "meal", s_items[i].meal);
        cJSON_AddItemToArray(arr, it);
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        return ESP_ERR_NO_MEM;
    }
    /* 先写临时文件再改名，避免写一半掉电损坏库 */
    FILE *f = fopen("/sdcard/dishes.tmp", "wb");
    esp_err_t ret = ESP_FAIL;
    if (f) {
        size_t len = strlen(txt);
        if (fwrite(txt, 1, len, f) == len) {
            fflush(f);
            fclose(f);
            remove(LIB_PATH);
            if (rename("/sdcard/dishes.tmp", LIB_PATH) == 0) {
                ret = ESP_OK;
            }
        } else {
            fclose(f);
        }
    }
    cJSON_free(txt);
    return ret;
}

static void parse_json(const char *txt)
{
    cJSON *root = cJSON_Parse(txt);
    if (!root) {
        return;
    }
    cJSON *arr = cJSON_GetObjectItem(root, "dishes");
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(root);
        return;
    }
    int n = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (n >= DISH_LIB_MAX) {
            break;
        }
        cJSON *nm = cJSON_GetObjectItem(it, "name");
        cJSON *ig = cJSON_GetObjectItem(it, "ing");
        cJSON *se = cJSON_GetObjectItem(it, "seasoning");
        cJSON *st = cJSON_GetObjectItem(it, "steps");
        cJSON *ml = cJSON_GetObjectItem(it, "meal");
        if (!cJSON_IsString(nm) || !nm->valuestring[0]) {
            continue;
        }
        memset(&s_items[n], 0, sizeof(s_items[n]));
        strlcpy(s_items[n].name, nm->valuestring, sizeof(s_items[n].name));
        strlcpy(s_items[n].ing, cJSON_IsString(ig) ? ig->valuestring : "", sizeof(s_items[n].ing));
        strlcpy(s_items[n].seasoning, cJSON_IsString(se) ? se->valuestring : "", sizeof(s_items[n].seasoning));
        strlcpy(s_items[n].steps, cJSON_IsString(st) ? st->valuestring : "", sizeof(s_items[n].steps));
        strlcpy(s_items[n].meal, cJSON_IsString(ml) ? ml->valuestring : "any", sizeof(s_items[n].meal));
        n++;
    }
    cJSON_Delete(root);
    if (n > 0) {
        s_count = n;
    }
}

esp_err_t dish_lib_load(void)
{
    if (!s_items) {
        s_items = heap_caps_calloc(DISH_LIB_MAX, sizeof(dish_item_t), MALLOC_CAP_SPIRAM);
        if (!s_items) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    copy_builtin();
    s_readonly = true;

    struct stat st;
    if (stat("/sdcard", &st) == 0) {
        s_readonly = false;
        char *txt = read_file(LIB_PATH);
        if (txt) {
            parse_json(txt);
            free(txt);
            ESP_LOGI(TAG, "已从 TF 卡载入 %d 道菜", s_count);
        } else {
            /* 首次：把内置库写进卡，之后台可改 */
            if (save_to_card() == ESP_OK) {
                ESP_LOGI(TAG, "首次初始化：已写入 %d 道菜到 TF 卡 dishes.json", s_count);
            } else {
                s_readonly = true;
                ESP_LOGW(TAG, "菜谱库写卡失败，暂用内置只读库");
            }
        }
    } else {
        ESP_LOGW(TAG, "TF 卡不可用，使用内置 %d 道菜（只读）", s_count);
    }
    s_loaded = true;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int dish_lib_count(void)
{
    return s_loaded ? s_count : 0;
}

bool dish_lib_readonly(void)
{
    return s_readonly;
}

bool dish_lib_get(int idx, dish_item_t *out)
{
    if (!s_loaded || idx < 0 || idx >= s_count || !out) {
        return false;
    }
    *out = s_items[idx];
    return true;
}

static int find_by_name(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_items[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void norm_meal(dish_item_t *d)
{
    if (strcmp(d->meal, "breakfast") && strcmp(d->meal, "lunch") &&
        strcmp(d->meal, "dinner") && strcmp(d->meal, "any")) {
        strlcpy(d->meal, "any", sizeof(d->meal));
    }
}

esp_err_t dish_lib_add(const dish_item_t *in)
{
    if (!in || !in->name[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_loaded) {
        dish_lib_load();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret;
    if (s_readonly) {
        ret = ESP_ERR_NOT_SUPPORTED;
    } else if (find_by_name(in->name) >= 0) {
        ret = ESP_ERR_INVALID_STATE;   /* 同名已存在 */
    } else {
        /* 库满时淘汰最早一条，保证新菜能持续积累 */
        bool evicted = false;
        if (s_count >= DISH_LIB_MAX) {
            for (int i = 0; i < s_count - 1; i++) {
                s_items[i] = s_items[i + 1];
            }
            s_count = DISH_LIB_MAX - 1;
            evicted = true;
        }
        s_items[s_count] = *in;
        norm_meal(&s_items[s_count]);
        s_count++;
        ret = save_to_card();
        if (ret != ESP_OK) {
            s_count--;
        } else if (evicted) {
            ESP_LOGI(TAG, "库已满 %d 道，淘汰最早一条", DISH_LIB_MAX);
        }
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t dish_lib_update(const char *orig_name, const dish_item_t *in)
{
    if (!orig_name || !in || !in->name[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret;
    int idx = find_by_name(orig_name);
    if (s_readonly) {
        ret = ESP_ERR_NOT_SUPPORTED;
    } else if (idx < 0) {
        ret = ESP_ERR_NOT_FOUND;
    } else {
        dish_item_t backup = s_items[idx];
        s_items[idx] = *in;
        norm_meal(&s_items[idx]);
        ret = save_to_card();
        if (ret != ESP_OK) {
            s_items[idx] = backup;
        }
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t dish_lib_remove(const char *name)
{
    if (!name) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret;
    int idx = find_by_name(name);
    if (s_readonly) {
        ret = ESP_ERR_NOT_SUPPORTED;
    } else if (idx < 0) {
        ret = ESP_ERR_NOT_FOUND;
    } else if (s_count <= 2) {
        ret = ESP_ERR_INVALID_STATE;   /* 至少留两道，保证能推荐 */
    } else {
        for (int i = idx; i < s_count - 1; i++) {
            s_items[i] = s_items[i + 1];
        }
        s_count--;
        ret = save_to_card();
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t dish_lib_reset(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_builtin();
    esp_err_t ret = s_readonly ? ESP_ERR_NOT_SUPPORTED : save_to_card();
    xSemaphoreGive(s_lock);
    return ret;
}

char *dish_lib_to_json(void)
{
    if (!s_loaded) {
        dish_lib_load();
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "readonly", s_readonly);
    cJSON_AddNumberToObject(root, "count", s_count);
    cJSON *arr = cJSON_AddArrayToObject(root, "dishes");
    for (int i = 0; i < s_count; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", s_items[i].name);
        cJSON_AddStringToObject(it, "ing", s_items[i].ing);
        cJSON_AddStringToObject(it, "seasoning", s_items[i].seasoning);
        cJSON_AddStringToObject(it, "steps", s_items[i].steps);
        cJSON_AddStringToObject(it, "meal", s_items[i].meal);
        cJSON_AddItemToArray(arr, it);
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return txt;   /* 调用者 cJSON_free */
}
