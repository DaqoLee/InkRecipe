#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

/* 设备运行时配置，存 NVS，断电不丢。
 * 网页后台修改后立即生效（下一次对话就用新值）。 */

#define CFG_MODEL_MAX     64
#define CFG_VOICE_MAX     48
#define CFG_TTS_MODEL_MAX 48
#define CFG_PERSONA_MAX   512
#define CFG_MEMORY_MAX    1024

/* 空闲（非饭点）显示内容模式 */
#define IDLE_MODE_QUOTE 0   /* 日历＋每日名言 */
#define IDLE_MODE_MUSIC 1   /* 日历＋每日歌曲推荐 */
#define IDLE_MODE_PHOTO 2   /* 后台选定的照片 */

/* 屏幕总模式 */
#define SCREEN_MODE_MIXED   0   /* 混合（默认）：饭点菜谱，其余按 idle_mode */
#define SCREEN_MODE_RECIPE  1   /* 只显示菜谱：到点更换，非饭点保持上一顿 */
#define SCREEN_MODE_CALENDAR 2  /* 只显示日历：名言/歌曲按 idle_mode */
#define SCREEN_MODE_PHOTO   3   /* 只显示照片 */

typedef struct {
    char llm_model[CFG_MODEL_MAX];        /* 对话模型，如 qwen-plus */
    char tts_model[CFG_TTS_MODEL_MAX];    /* 合成模型，如 cosyvoice-v3-flash */
    char tts_voice[CFG_VOICE_MAX];        /* 音色，如 longanyang */
    char persona[CFG_PERSONA_MAX];        /* 角色设定（system prompt） */
    char memory[CFG_MEMORY_MAX];          /* 长期记忆，每次对话自动带上 */
    int idle_mode;                        /* 空闲内容模式，见上 */
    int screen_mode;                      /* 屏幕总模式，见上 */
} app_cfg_t;

/* 从 NVS 载入；没有存过则填默认值 */
esp_err_t cfg_load(void);

/* 取当前配置（只读指针，进程内有效） */
const app_cfg_t *cfg_get(void);

/* 保存并持久化。字段为空字符串时保留原值，便于部分更新。 */
esp_err_t cfg_save(const app_cfg_t *in);

/* 恢复出厂默认（不含 Wi-Fi / API Key） */
esp_err_t cfg_reset(void);

/* 默认值常量，供网页展示 */
const char *cfg_default_persona(void);