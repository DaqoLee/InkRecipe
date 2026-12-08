#include <string.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "app_cfg.h"

static const char *TAG = "cfg";
#define NVS_NS "assistant"

static const char *DEFAULT_PERSONA =
    "你是一个装在桌面小音箱里的语音助手，性格轻松幽默、像个熟朋友。"
    "回答简短口语化，控制在两三句话以内，可以适度俏皮吐槽，"
    "但不要油腻、不说教、不硬凑笑话。"
    "用户提到不能吃的东西（比如猫、拖鞋）时，友好地调侃一句再给正经建议。"
    "不要使用列表、Markdown 或表情符号，因为你的回答会被直接朗读出来。";

static app_cfg_t s_cfg;
static bool s_loaded = false;

const char *cfg_default_persona(void)
{
    return DEFAULT_PERSONA;
}

static void set_defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    strlcpy(s_cfg.llm_model, CONFIG_ASSISTANT_LLM_MODEL, sizeof(s_cfg.llm_model));
    strlcpy(s_cfg.tts_model, CONFIG_ASSISTANT_TTS_MODEL, sizeof(s_cfg.tts_model));
    strlcpy(s_cfg.tts_voice, CONFIG_ASSISTANT_TTS_VOICE, sizeof(s_cfg.tts_voice));
    strlcpy(s_cfg.persona, DEFAULT_PERSONA, sizeof(s_cfg.persona));
    s_cfg.memory[0] = '\0';
    s_cfg.idle_mode = IDLE_MODE_QUOTE;
    s_cfg.screen_mode = SCREEN_MODE_MIXED;
}

/* 读一个字符串键；不存在或读失败则保留 dst 现值 */
static void read_str(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        return;
    }
    dst[cap - 1] = '\0';
}

esp_err_t cfg_load(void)
{
    set_defaults();

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* 首次启动没有命名空间，用默认值 */
        s_loaded = true;
        ESP_LOGI(TAG, "使用默认配置");
        return ESP_OK;
    }
    read_str(h, "llm_model", s_cfg.llm_model, sizeof(s_cfg.llm_model));
    read_str(h, "tts_model", s_cfg.tts_model, sizeof(s_cfg.tts_model));
    read_str(h, "tts_voice", s_cfg.tts_voice, sizeof(s_cfg.tts_voice));
    read_str(h, "persona", s_cfg.persona, sizeof(s_cfg.persona));
    read_str(h, "memory", s_cfg.memory, sizeof(s_cfg.memory));
    int32_t im = IDLE_MODE_QUOTE;
    if (nvs_get_i32(h, "idle_mode", &im) == ESP_OK && im >= 0 && im <= 2) {
        s_cfg.idle_mode = (int)im;
    }
    int32_t sm = SCREEN_MODE_MIXED;
    if (nvs_get_i32(h, "screen_mode", &sm) == ESP_OK && sm >= 0 && sm <= 3) {
        s_cfg.screen_mode = (int)sm;
    }
    nvs_close(h);

    s_loaded = true;
    ESP_LOGI(TAG, "配置已载入: model=%s voice=%s", s_cfg.llm_model, s_cfg.tts_voice);
    return ESP_OK;
}

const app_cfg_t *cfg_get(void)
{
    if (!s_loaded) {
        cfg_load();
    }
    return &s_cfg;
}

esp_err_t cfg_save(const app_cfg_t *in)
{
    if (!in) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_loaded) {
        cfg_load();
    }

    /* 空字符串表示不改该项 */
    if (in->llm_model[0]) {
        strlcpy(s_cfg.llm_model, in->llm_model, sizeof(s_cfg.llm_model));
    }
    if (in->tts_model[0]) {
        strlcpy(s_cfg.tts_model, in->tts_model, sizeof(s_cfg.tts_model));
    }
    if (in->tts_voice[0]) {
        strlcpy(s_cfg.tts_voice, in->tts_voice, sizeof(s_cfg.tts_voice));
    }
    /* persona / memory 允许清空，故用显式标志无法表达；
     * 这里约定：调用方要清空时传单个空格 " "，落库时转为空串。 */
    if (in->persona[0]) {
        if (strcmp(in->persona, " ") == 0) {
            s_cfg.persona[0] = '\0';
        } else {
            strlcpy(s_cfg.persona, in->persona, sizeof(s_cfg.persona));
        }
    }
    if (in->memory[0]) {
        if (strcmp(in->memory, " ") == 0) {
            s_cfg.memory[0] = '\0';
        } else {
            strlcpy(s_cfg.memory, in->memory, sizeof(s_cfg.memory));
        }
    }
    /* -1 表示不改（后台部分更新时缺省） */
    if (in->idle_mode >= IDLE_MODE_QUOTE && in->idle_mode <= IDLE_MODE_PHOTO) {
        s_cfg.idle_mode = in->idle_mode;
    }
    if (in->screen_mode >= SCREEN_MODE_MIXED && in->screen_mode <= SCREEN_MODE_PHOTO) {
        s_cfg.screen_mode = in->screen_mode;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "llm_model", s_cfg.llm_model);
    nvs_set_str(h, "tts_model", s_cfg.tts_model);
    nvs_set_str(h, "tts_voice", s_cfg.tts_voice);
    nvs_set_str(h, "persona", s_cfg.persona);
    nvs_set_str(h, "memory", s_cfg.memory);
    nvs_set_i32(h, "idle_mode", s_cfg.idle_mode);
    nvs_set_i32(h, "screen_mode", s_cfg.screen_mode);
    err = nvs_commit(h);
    nvs_close(h);

    ESP_LOGI(TAG, "配置已保存: model=%s voice=%s", s_cfg.llm_model, s_cfg.tts_voice);
    return err;
}

esp_err_t cfg_reset(void)
{
    set_defaults();
    app_cfg_t copy = s_cfg;
    /* 让 save 不跳过空 memory：用空格约定 */
    strlcpy(copy.memory, " ", sizeof(copy.memory));
    return cfg_save(&copy);
}