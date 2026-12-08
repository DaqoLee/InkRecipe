/*
 * ESP32-S3 语音对话助手（INMP441 + MAX98357）
 *
 * 流程：按住 BOOT 键说话 → 松开 → 语音识别 → 大模型对话 → 喇叭朗读
 *
 * 引脚见 app_config.h，参数在 idf.py menuconfig → 语音助手设置
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "esp_sntp.h"
#include <time.h>

#include "app_config.h"
#include "audio_board.h"
#include "wifi_sta.h"
#include "asr_client.h"
#include "llm_client.h"
#include "tts_client.h"
#include "sd_photo.h"
#include "epd/epd_driver.h"
#include "wake_word.h"
#include "app_cfg.h"
#include "geo_loc.h"
#include "web_admin.h"
#include "display_content.h"
#include "sd_log.h"
#include "dish_lib.h"
#include "power_mgr.h"
#include "battery.h"
#include "esp_heap_caps.h"

static const char *TAG = "main";

/* 墨水屏 + TF 卡显示任务。
 * 独立低优先级任务：刷屏等待 BUSY 时只是 vTaskDelay，
 * 不会阻塞按键检测、录音或网络收发，语音功能不受影响。 */
static void epd_photo_task(void *arg)
{
    /* 稍等系统稳定（Wi-Fi/音频已就绪）再动 SPI 与 SD */
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* 刷屏期间暂停唤醒：实测墨水屏工作噪声会被误判成唤醒词 */
    wake_pause(true);

    esp_err_t err = screen_driver_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "墨水屏初始化失败: %s（未接屏可忽略，语音功能不受影响）",
                 esp_err_to_name(err));
        wake_pause(false);
        display_content_photo_done();
        vTaskDelete(NULL);
        return;
    }

    if (sd_photo_mount() == ESP_OK) {
        dish_lib_load();   /* 菜谱库以 TF 卡为准，首次自动写入内置 10 道 */
        if (sd_log_attach_file() == ESP_OK) {
            ESP_LOGI(TAG, "日志已开始写入 TF 卡 voice_log.txt");
        }
    }

    /* 不再刷开机照片（hero）：直接交给内容调度显示当前模式内容。
     * 不进 deep sleep：内容调度稍后还要刷屏，深睡后需硬复位才能唤醒面板 */
    wake_pause(false);
    display_content_photo_done();
    ESP_LOGI(TAG, "屏幕/卡就绪，交由内容调度显示");
    vTaskDelete(NULL);
}

#define BTN_DEBOUNCE_MS      30
#define BTN_MIN_HOLD_MS      200
#define REC_CHUNK_SAMPLES    1600  /* 100ms @16kHz，符合服务端建议的帧长 */

static bool button_pressed(void)
{
    return gpio_get_level(BOOT_BTN_GPIO) == 0;
}

/* 短促提示音，让用户知道可以说话了 */
static void beep(int freq_hz, int ms)
{
    int samples = AUDIO_SAMPLE_RATE * ms / 1000;
    int16_t *buf = malloc(samples * sizeof(int16_t));
    if (!buf) {
        return;
    }
    for (int i = 0; i < samples; i++) {
        /* 简单的正弦，带淡入淡出避免爆音 */
        double t = (double)i / AUDIO_SAMPLE_RATE;
        double env = 1.0;
        int fade = AUDIO_SAMPLE_RATE / 100;  /* 10ms */
        if (i < fade) {
            env = (double)i / fade;
        } else if (i > samples - fade) {
            env = (double)(samples - i) / fade;
        }
        buf[i] = (int16_t)(3000.0 * env * sin(2.0 * M_PI * freq_hz * t));
    }
    audio_board_play(buf, samples);
    free(buf);
}

/* 运行看门狗：每 30 秒记录内存；连续失败或内存枯竭则重启自愈 */
static volatile int s_fail_streak = 0;

static void watchdog_task(void *arg)
{
    int low_mem_rounds = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        size_t free_i = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t big_i = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        ESP_LOGI("wd", "内部RAM 空闲=%u 最大块=%u 连续失败=%d",
                 (unsigned)free_i, (unsigned)big_i, s_fail_streak);
        /* 网络波动会连续失败但不需要重启（重连自愈）；
         * 只有长时间完全不恢复才重启兜底 */
        if (s_fail_streak >= 10) {
            ESP_LOGE("wd", "连续 %d 次对话失败，重启恢复", s_fail_streak);
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
        /* 保底：只有真正建不了语音任务才重启。
         * TLS 大缓冲已走 PSRAM，内部连续块只需容纳 WS 任务栈(6144+TCB)，
         * 实测 7424 时对话/播报全部正常——阈值 9000 会误杀，降到 6800。 */
        if (free_i < 12000 || big_i < 6800) {
            low_mem_rounds++;
            if (low_mem_rounds >= 2) {
                ESP_LOGE("wd", "内部RAM/连续块不足(空闲=%u 最大块=%u)，重启恢复",
                         (unsigned)free_i, (unsigned)big_i);
                    vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
        } else {
            low_mem_rounds = 0;
        }
    }
}

/* 语义意图识别：交给大模型判断，不靠关键词匹配。
 * 返回 JSON：{"food":true/false,"new":true/false,"meal":"breakfast|lunch|dinner"}
 * food=是否想要菜品推荐；new=是否要换掉/不同于当前的；meal=餐别。
 * 失败时返回 false，调用方按普通对话处理。 */
typedef struct {
    bool food;
    bool want_new;
    bool has_ing;      /* 用户报出了现有食材 */
    int meal;
    int mode;          /* 屏幕模式切换：-1无 0混合 1菜谱 2日历 3照片 */
    int idle;          /* 空闲/日历内容：-1无 0名言 1歌曲 2照片 */
    int ask;           /* 追问屏幕菜谱：-1无 0菜名 1食材 2调料 3做法 */
    int idx;           /* 追问哪道：-1全部 0第一道 1第二道 */
} food_intent_t;

static bool detect_food_intent(const char *text, food_intent_t *out)
{
    out->food = false;
    out->want_new = false;
    out->has_ing = false;
    out->meal = DISPLAY_MEAL_LUNCH;
    out->mode = -1;
    out->idle = -1;
    out->ask = -1;
    out->idx = -1;

    char buf[448];
    esp_err_t err = llm_generate(
        "你是意图分类器。只输出JSON，不要解释。"
        "格式：{\"food\":true,\"new\":true,\"ing\":true,\"meal\":\"lunch\",\"mode\":\"\",\"idle\":\"\",\"ask\":\"\",\"idx\":\"\"}。"
        "ing：用户列举了厨房/冰箱里现有的食材（如'有土豆和鸡蛋'）为true，否则false。"
        "food：想要推荐菜/问吃什么/想换菜/嫌当前菜不好 都为true；闲聊问时间天气等为false。"
        "new：想要不同于当前的菜（换菜/再来几个/不想吃这些/重新推荐）为true；"
        "只是问当前推荐是什么则为false。"
        "meal：breakfast/lunch/dinner，提到早上早餐为breakfast，晚上晚饭为dinner，"
        "中午下午或未说明为lunch。"
        "mode：用户要切换屏幕显示模式时填 mixed(混合)/recipe(菜谱)/calendar(日历)/photo(照片)，"
        "如'切换到菜谱模式''只看照片''换成日历''恢复混合模式'；没有切换意图填空字符串。"
        "idle：用户要换日历内容/空闲显示内容时填 quote(名言)/music(歌曲)/photo(照片)，"
        "如'显示歌曲''换成名言''空闲时看照片'；没有填空字符串。"
        "切换模式/内容的请求 food 一律为 false。"
        "ask：仅当用户明确追问屏幕上推荐的那两道菜时才填——"
        "问有什么菜/菜名/今天吃什么填name；问需要什么食材/买什么菜填ing；"
        "问需要什么调料/佐料/腌料填season；问怎么做/做法/步骤/烧法填steps；其他填空。"
        "重要：问知识/解释的问题一律不算ask也不算food，全部填空走普通对话——"
        "如'北豆腐是什么''为什么叫北豆腐''XX和YY有什么区别''XX有什么营养'"
        "'XX怎么保存''XX是什么味道'，即使提到食材名也是在问知识，不是要菜谱。"
        "idx：追问第一道/第二个/前面那道填one，第二道/后面那道填two，未指明填空。"
        "ask非空时 food 一律为 false。",
        text, buf, sizeof(buf), 120);
    if (err != ESP_OK) {
        /* 网络瞬断（HTTP_CONNECT 等）重试一次：分类失败会把报食材
         * 误降级成普通聊天（只回答不上屏），实测发生过，必须兜底 */
        ESP_LOGW(TAG, "意图识别请求失败(%s)，重试一次", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(300));
        err = llm_generate(
            "你是意图分类器。只输出JSON，不要解释。"
            "格式：{\"food\":true,\"new\":true,\"ing\":true,\"meal\":\"lunch\",\"mode\":\"\",\"idle\":\"\",\"ask\":\"\",\"idx\":\"\"}。"
            "ing：用户列举了厨房/冰箱里现有的食材（如'有土豆和鸡蛋'）为true，否则false。"
            "food：想要推荐菜/问吃什么/想换菜/嫌当前菜不好 都为true；闲聊问时间天气等为false。"
            "new：想要不同于当前的菜为true；只是问当前推荐是什么则为false。"
            "meal：breakfast/lunch/dinner，未说明为lunch。"
            "mode：切换屏幕模式填 mixed/recipe/calendar/photo，否则空。"
            "idle：换空闲/日历内容填 quote/music/photo，否则空。"
            "切换模式/内容的请求 food 一律为 false。"
            "ask：仅追问屏幕上那两道菜时填 name/ing/season/steps，否则空。"
            "问知识/解释的问题一律不算ask也不算food，全部填空走普通对话。"
            "idx：第一道填one，第二道填two，未指明空。ask非空时 food 一律为 false。",
            text, buf, sizeof(buf), 120);
    }
    if (err != ESP_OK) {
        return false;
    }
    char *a2 = strchr(buf, '{');
    char *b2 = a2 ? strrchr(a2, '}') : NULL;
    if (!a2 || !b2) {
        return false;
    }
    b2[1] = '\0';
    cJSON *root = cJSON_Parse(a2);
    if (!root) {
        return false;
    }
    cJSON *f = cJSON_GetObjectItem(root, "food");
    cJSON *n = cJSON_GetObjectItem(root, "new");
    cJSON *ig = cJSON_GetObjectItem(root, "ing");
    cJSON *m = cJSON_GetObjectItem(root, "meal");
    out->food = cJSON_IsTrue(f);
    out->want_new = cJSON_IsTrue(n);
    out->has_ing = cJSON_IsTrue(ig);
    if (cJSON_IsString(m)) {
        if (strcmp(m->valuestring, "breakfast") == 0) {
            out->meal = DISPLAY_MEAL_BREAKFAST;
        } else if (strcmp(m->valuestring, "dinner") == 0) {
            out->meal = DISPLAY_MEAL_DINNER;
        }
    }
    cJSON *md = cJSON_GetObjectItem(root, "mode");
    if (cJSON_IsString(md) && md->valuestring[0]) {
        const char *v = md->valuestring;
        if (strcmp(v, "mixed") == 0) out->mode = SCREEN_MODE_MIXED;
        else if (strcmp(v, "recipe") == 0) out->mode = SCREEN_MODE_RECIPE;
        else if (strcmp(v, "calendar") == 0) out->mode = SCREEN_MODE_CALENDAR;
        else if (strcmp(v, "photo") == 0) out->mode = SCREEN_MODE_PHOTO;
    }
    cJSON *id = cJSON_GetObjectItem(root, "idle");
    if (cJSON_IsString(id) && id->valuestring[0]) {
        const char *v = id->valuestring;
        if (strcmp(v, "quote") == 0) out->idle = IDLE_MODE_QUOTE;
        else if (strcmp(v, "music") == 0) out->idle = IDLE_MODE_MUSIC;
        else if (strcmp(v, "photo") == 0) out->idle = IDLE_MODE_PHOTO;
    }
    cJSON *ak = cJSON_GetObjectItem(root, "ask");
    if (cJSON_IsString(ak) && ak->valuestring[0]) {
        const char *v = ak->valuestring;
        if (strcmp(v, "name") == 0) out->ask = 0;
        else if (strcmp(v, "ing") == 0) out->ask = 1;
        else if (strcmp(v, "season") == 0) out->ask = 2;
        else if (strcmp(v, "steps") == 0) out->ask = 3;
    }
    cJSON *ix = cJSON_GetObjectItem(root, "idx");
    if (cJSON_IsString(ix) && ix->valuestring[0]) {
        if (strcmp(ix->valuestring, "one") == 0) out->idx = 0;
        else if (strcmp(ix->valuestring, "two") == 0) out->idx = 1;
    }
    cJSON_Delete(root);
    return true;
}

/* 一次完整对话。
 * button_mode=true：按住 BOOT 说话、松开结束（原有方式）。
 * button_mode=false：唤醒词触发，免提说话，静音约 1.2s 自动结束。 */
#define CONVO_MAX_ROUNDS 20  /* 免提连续对话轮数上限（防呆，说"再见"或静音可提前退出） */

/* 当前是否处于追问轮（仅主任务读写）：影响静音判定宽松度 */
static bool g_followup_round = false;

/* 单轮对话。返回 true=免提会话继续接着听；false=会话结束 */
static bool do_conversation_round(bool button_mode)
{
    static int16_t pcm[REC_CHUNK_SAMPLES];
    char text[768];
    char reply[1024];

    beep(880, 80);

    if (asr_start() != ESP_OK) {
        ESP_LOGE(TAG, "无法开始识别");
        s_fail_streak++;
        beep(300, 200);
        return false;
    }
    ESP_LOGI(TAG, "请说话…（%s）", button_mode ? "松开按键结束" : "停顿一秒自动结束");

    int64_t start_us = esp_timer_get_time();
    int total_samples = 0;
    int64_t last_voice_us = start_us;
    bool got_voice = false;
    bool silence_exit = false;   /* 整段没人说话：正常退出，不算链路失败 */

    /* 自适应噪声底：开头几块测环境噪声，语音阈值=噪声底×3（下限600）。
     * 旧版固定 avg>400 太敏感，喇叭尾音/环境噪声就误判"有人说话"，
     * 导致没人说话却循环播"没听清"。 */
    int noise_floor = 0;
    int noise_cnt = 0;
    int voice_run = 0;           /* 连续超阈块数，需持续0.2秒才算说话 */
    int chunk_ms = REC_CHUNK_SAMPLES * 1000 / AUDIO_SAMPLE_RATE;
    int voice_need = (200 + chunk_ms - 1) / chunk_ms;   /* 0.2秒对应块数 */

    while (true) {
        int n = audio_board_record(pcm, REC_CHUNK_SAMPLES);
        if (n > 0) {
            asr_feed(pcm, n);
            total_samples += n;

            /* 统计本块平均幅度，用于免提模式的静音判定 */
            int64_t sum = 0;
            for (int i = 0; i < n; i++) {
                int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
                sum += v;
            }
            int avg = (int)(sum / n);
            int64_t now = esp_timer_get_time();

            /* 前0.4秒采样建立噪声底 */
            if (noise_cnt < 4) {
                noise_floor = (noise_floor * noise_cnt + avg) / (noise_cnt + 1);
                noise_cnt++;
            }
            /* 阈值=噪声底+200（下限500）：旧版×3/最低600把正常说话也挡掉了
             * （实测静音均值~300、说话均值500-1500），加法余量更贴合实际 */
            int voice_th = noise_floor + 200;
            if (voice_th < 500) voice_th = 500;

            if (avg > voice_th) {
                voice_run++;
                if (voice_run >= voice_need) {   /* 持续超阈才认定说话 */
                    last_voice_us = now;
                    got_voice = true;
                }
            } else {
                voice_run = 0;
                /* 安静时缓慢更新噪声底，适应环境变化 */
                if (noise_cnt >= 4 && avg < noise_floor) {
                    noise_floor = (noise_floor * 7 + avg) / 8;
                }
            }

            if (!button_mode) {
                /* 说过话之后静音结束：首轮1.2秒（防误停），追问轮2.2秒（留思考时间）；
                 * 全程没人说话：首轮8秒、追问轮6秒超时退出会话 */
                int sil_ms  = g_followup_round ? 2200 : 1200;
                int idle_ms = g_followup_round ? 6000 : 8000;
                if (got_voice && (now - last_voice_us) / 1000 > sil_ms) {
                    break;
                }
                if (!got_voice && (now - start_us) / 1000 > idle_ms) {
                    ESP_LOGW(TAG, "未检测到说话，超时");
                    silence_exit = true;
                    break;
                }
            }
        }
        if (button_mode && !button_pressed()) {
            break;
        }
        if ((esp_timer_get_time() - start_us) / 1000 > CONFIG_ASSISTANT_MAX_RECORD_MS) {
            ESP_LOGW(TAG, "达到单次最长录音时长，自动结束");
            break;
        }
    }

    int held_ms = (int)((esp_timer_get_time() - start_us) / 1000);
    if (!button_mode && !got_voice) {
        /* 免提：整段没人说话（含追问等待期走开）→ 静默结束会话 */
        asr_abort();
        return false;
    }
    if ((button_mode && held_ms < BTN_MIN_HOLD_MS) || total_samples < REC_CHUNK_SAMPLES) {
        ESP_LOGW(TAG, "录音时间太短");
        asr_abort();
        return false;
    }
    ESP_LOGI(TAG, "录音结束，共 %.1f 秒音频", (double)total_samples / AUDIO_SAMPLE_RATE);

    beep(660, 60);

    if (asr_finish(text, sizeof(text)) != ESP_OK || text[0] == '\0') {
        ESP_LOGW(TAG, "没听清");
        asr_abort();
        if (silence_exit) {
            return false;   /* 没人说话：静默退出会话，不计数不播报 */
        }
        s_fail_streak++;
        tts_speak("没听清，请再说一遍。");
        return !button_mode;   /* 免提：继续接着听 */
    }
    s_fail_streak = 0;   /* 识别成功即链路健康 */
    ESP_LOGI(TAG, "你说：%s", text);
    asr_abort();

    /* 连续对话退出词（口语化覆盖：退一下/拜拜/先这样等） */
    if (!button_mode && (strstr(text, "再见") || strstr(text, "拜拜") ||
        strstr(text, "不聊了") || strstr(text, "不说了") || strstr(text, "退出") ||
        strstr(text, "退一下") || strstr(text, "退下") || strstr(text, "结束对话") ||
        strstr(text, "先这样") || strstr(text, "就这样吧") || strstr(text, "没事了") ||
        strstr(text, "不用了") || strstr(text, "好了好了"))) {
        tts_speak("好的，有需要再叫我。");
        return false;
    }

    /* 菜谱类问题：生成菜谱 → 屏幕立即显示 → 喇叭报菜名 */
    /* 电量询问：直接播报，不走大模型 */
    if (strstr(text, "电量") || strstr(text, "电池") || strstr(text, "多少电") ||
        strstr(text, "还剩多少")) {
        /* 不再推断是否接电源：如实按电压播报电量 */
        snprintf(reply, sizeof(reply), "电池还有百分之%d，电压%.2f伏。",
                 battery_percent(), battery_voltage());
        tts_speak(reply);
        return !button_mode;
    }

    food_intent_t fi;
    bool got_intent = detect_food_intent(text, &fi);
    if (!got_intent) {
        ESP_LOGW(TAG, "意图识别失败，按普通对话继续");
    }
    /* 语音切换屏幕模式/内容 */
    if (got_intent && (fi.mode >= 0 || fi.idle >= 0)) {
        app_cfg_t in;
        memset(&in, 0, sizeof(in));
        in.idle_mode = fi.idle;      /* -1=不改 */
        in.screen_mode = fi.mode;
        /* "只看照片"会同时命中 mode=photo 和 idle=photo：
         * 照片模式不用空闲设置，忽略 idle 避免播报歧义 */
        if (fi.mode == SCREEN_MODE_PHOTO && fi.idle == IDLE_MODE_PHOTO) {
            in.idle_mode = -1;
            fi.idle = -1;
        }
        if (cfg_save(&in) == ESP_OK) {
            static const char *MODE_CN[] = {"混合", "菜谱", "日历", "照片"};
            static const char *IDLE_CN[] = {"每日名言", "每日歌曲", "照片"};
            char what[96] = "";
            if (fi.mode >= 0) {
                snprintf(what, sizeof(what), "%s模式", MODE_CN[fi.mode]);
            }
            if (fi.idle >= 0) {
                size_t l = strlen(what);
                snprintf(what + l, sizeof(what) - l, "%s%s",
                         l ? "，内容换成" : "内容换成", IDLE_CN[fi.idle]);
            }
            ESP_LOGI(TAG, "语音切换：%s", what);
            snprintf(reply, sizeof(reply), "好的，已切换到%s，屏幕马上更新。", what);
        } else {
            snprintf(reply, sizeof(reply), "切换失败，请稍后再试。");
        }
        tts_speak(reply);
        return !button_mode;
    }
    /* 追问屏幕上的菜谱：菜名/食材/调料/做法，可指序号。
     * 但若用户明确报出了现有食材（has_ing），优先按他的食材推荐，
     * 不能被"需要什么食材"这类追问截走去报屏幕上的菜。 */
    if (got_intent && fi.ask >= 0 && !fi.has_ing) {
        display_recipe_t r[2];
        if (!display_content_get_shown(r)) {
            snprintf(reply, sizeof(reply),
                     "现在屏幕上没有菜谱，跟我说想要吃什么，我给你推荐两道。");
            tts_speak(reply);
            return !button_mode;
        }
        int from = (fi.idx == -1) ? 0 : fi.idx;
        int to = (fi.idx == -1) ? 1 : fi.idx;
        static const char *ASK_HEAD[] = {
            "今天推荐的是：", "需要的食材：", "需要的调料：", "做法是这样的：" };
        char body[820] = "";
        size_t off = 0;
        off += snprintf(body + off, sizeof(body) - off, "%s", ASK_HEAD[fi.ask]);
        for (int i = from; i <= to; i++) {
            if (fi.idx == -1) {
                off += snprintf(body + off, sizeof(body) - off,
                                "%s%s。", i ? "第二道，" : "第一道，", r[i].title);
            } else {
                off += snprintf(body + off, sizeof(body) - off, "%s。", r[i].title);
            }
            if (fi.ask == 1 && r[i].ing[0]) {
                off += snprintf(body + off, sizeof(body) - off, "要准备%s。", r[i].ing);
            } else if (fi.ask == 2) {
                if (r[i].seasoning[0]) {
                    off += snprintf(body + off, sizeof(body) - off, "调料用%s。",
                                    r[i].seasoning);
                } else {
                    off += snprintf(body + off, sizeof(body) - off,
                                    "这道菜的调料混在食材里了，没单独记。");
                }
            } else if (fi.ask == 3 && r[i].steps[0]) {
                off += snprintf(body + off, sizeof(body) - off, "%s", r[i].steps);
            }

        }
        ESP_LOGI(TAG, "追问菜谱：ask=%d idx=%d", fi.ask, fi.idx);
        strlcpy(reply, body, sizeof(reply));
        tts_speak(reply);
        return !button_mode;
    }
    if (got_intent && (fi.food || fi.has_ing)) {
        display_recipe_t r[2];
        /* "没要换新"且屏幕已有菜谱时播报屏幕那份——不再限定饭点。
         * 但用户报出现有食材（has_ing）时优先级最高：必须按他的食材
         * 重新推荐上屏，不能被"播报现有"截走 */
        if (!fi.want_new && !fi.has_ing && display_content_get_shown(r)) {
            ESP_LOGI(TAG, "饭点问现有菜谱：播报屏幕内容");
            snprintf(reply, sizeof(reply),
                     "屏幕上推荐的是：%s，和%s。食材和做法都在屏幕上，照着做就行。",
                     r[0].title, r[1].title);
            tts_speak(reply);
            return !button_mode;
        }
        /* 要新菜：生成 → 存卡 → 上屏 → 播报 */
        ESP_LOGI(TAG, "语义意图：菜品推荐(new=%d, ing=%d, meal=%d)",
                 fi.want_new, fi.has_ing, fi.meal);
        bool from_llm = false;
        char quip[200] = "";
        if (fi.has_ing) {
            /* 用户报了现有食材：按食材推荐，并对不能吃的东西调侃一句 */
            display_content_make_recipes_with(text, (display_meal_t)fi.meal,
                                              r, &from_llm, quip, sizeof(quip));
        } else {
            display_content_make_recipes((display_meal_t)fi.meal, r, &from_llm);
        }
        display_content_push_recipes((display_meal_t)fi.meal, r, from_llm);
        if (quip[0]) {
            snprintf(reply, sizeof(reply),
                     "%s 用你手上的食材，做%s或者%s吧，做法已经显示在屏幕上了。",
                     quip, r[0].title, r[1].title);
        } else {
            snprintf(reply, sizeof(reply),
                     "给你推荐两道菜：%s，和%s。食材和做法已经显示在屏幕上，照着做就行。",
                     r[0].title, r[1].title);
        }
        tts_speak(reply);
        return !button_mode;
    }

    if (llm_chat(text, reply, sizeof(reply)) != ESP_OK || reply[0] == '\0') {
        ESP_LOGE(TAG, "对话失败");
        tts_speak("抱歉，我这边出了点问题，请再说一次。");
        return !button_mode;
    }

    tts_speak(reply);
    return !button_mode;   /* 免提：回答完继续接着听 */
}

/* 免提会话：唤醒后一轮接一轮自动接着听，说"再见/不说了"或
 * 静音整段/达到轮数上限退出。按键模式仍为单轮。 */
static void do_conversation(bool button_mode)
{
    int round = 0;
    g_followup_round = false;
    do {
        if (!do_conversation_round(button_mode)) {
            g_followup_round = false;
            break;
        }
        round++;
        g_followup_round = true;
        if (round >= CONVO_MAX_ROUNDS) {   /* 轮数上限：不再播报，静默退出 */
            g_followup_round = false;
            ESP_LOGI(TAG, "连续对话达上限 %d 轮，退出会话", CONVO_MAX_ROUNDS);
            break;
        }
        /* 连续对话提示音：短促两声表示"我还在听" */
        beep(1244, 60);
        vTaskDelay(pdMS_TO_TICKS(90));
        beep(1244, 60);
    } while (!button_mode);
}

/* 离线自检：麦克风直通喇叭，并周期性打印录音电平。
 * 用来在没填 API Key 时确认麦克风和喇叭都是好的。
 * 按住 BOOT 键开机即可进入，松开按键连按三次（或复位）退出。 */
static void selftest_loop(void)
{
    static int16_t pcm[REC_CHUNK_SAMPLES];

    ESP_LOGI(TAG, "==== 离线自检模式 ====");
    ESP_LOGI(TAG, "麦克风直通喇叭。对着板子说话应能听到自己的声音。");
    ESP_LOGI(TAG, "每 5 秒打印一次录音电平，说话时应在数百以上，静音时接近 0。");
    ESP_LOGI(TAG, "复位开发板即可退出自检。");

    beep(1318, 120);
    vTaskDelay(pdMS_TO_TICKS(150));
    beep(1760, 200);

    int64_t last_report = esp_timer_get_time();
    int32_t peak_window = 0;
    int64_t sum_window = 0;
    int cnt_window = 0;

    while (true) {
        int n = audio_board_record(pcm, REC_CHUNK_SAMPLES);
        if (n > 0) {
            /* 直通播放 */
            audio_board_play(pcm, n);

            /* 统计电平 */
            for (int i = 0; i < n; i++) {
                int32_t v = pcm[i];
                if (v < 0) {
                    v = -v;
                }
                if (v > peak_window) {
                    peak_window = v;
                }
                sum_window += v;
                cnt_window++;
            }
        }

        int64_t now = esp_timer_get_time();
        if ((now - last_report) / 1000 > 5000) {
            int avg = cnt_window > 0 ? (int)(sum_window / cnt_window) : 0;
            if (peak_window < 50) {
                ESP_LOGI(TAG, "录音电平 峰值=%" PRId32 " 均值=%d —— 基本静音", peak_window, avg);
            } else {
                ESP_LOGI(TAG, "录音电平 峰值=%" PRId32 " 均值=%d —— 有声音", peak_window, avg);
            }
            peak_window = 0;
            sum_window = 0;
            cnt_window = 0;
            last_report = now;
        }
    }
}

/* IP 定位后台刷新（不阻塞启动主流程） */
static void geo_refresh_task(void *arg)
{
    geo_loc_refresh();
    vTaskDelete(NULL);
}

/* 开机后无网络自检：录音 8 秒统计电平，判断 INMP441 是否真的在出数据。
 * 只在每次上电时跑一次，不影响后续对话。 */
static void mic_health_check(void)
{
    static int16_t pcm[REC_CHUNK_SAMPLES];
    int32_t peak = 0;
    int64_t sum = 0;
    int cnt = 0;
    int64_t t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) / 1000 < 1500) {   /* 1.5秒足够判断麦克风是否出数据 */
        int n = audio_board_record(pcm, REC_CHUNK_SAMPLES);
        for (int i = 0; i < n; i++) {
            int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
            if (v > peak) {
                peak = v;
            }
            sum += v;
            cnt++;
        }
    }
    int avg = cnt > 0 ? (int)(sum / cnt) : 0;
    if (peak < 30) {
        ESP_LOGW(TAG, "麦克风电平极低（峰值=%" PRId32 " 均值=%d）。", peak, avg);
        ESP_LOGW(TAG, "若刚才有说话声，请检查 INMP441 接线：SCK=38 SD=39 WS=40，及 L/R 是否接 GND 或 3.3V");
    } else {
        ESP_LOGI(TAG, "麦克风自检通过：峰值=%" PRId32 " 均值=%d（静音时均值应小于 100）", peak, avg);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "==== ESP32-S3 语音助手启动 ====");

    /* 一键开关机：立即拉高 IO8 保持 MOS 供电（必须最先做） */
    power_hold_init();

    /* 日志落盘：尽早接管，早期日志先存内存，TF 挂载后补写 */
    sd_log_init();

    /* NVS 是 Wi-Fi 驱动需要的 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 若开机时按着 BOOT 键，进入离线自检，不联网也不需要 API Key。
     * 注意：必须在 audio_board_init() 之后读取按键，
     * 因为按键引脚是在那里才配置成输入上拉的，
     * 提前读会得到浮空的低电平，从而每次都误入自检。 */
    bool selftest = false;

    if (strlen(CONFIG_ASSISTANT_API_KEY) < 10) {
        ESP_LOGW(TAG, "尚未填入阿里云百炼 API Key，语音功能不可用（可用自检模式验证硬件）");
    }

    /* 载入后台可改的配置（音色/模型/角色/长期记忆） */
    cfg_load();
    geo_loc_init();   /* 载入缓存定位城市，立即可用 */

    ESP_ERROR_CHECK(audio_board_init());
    /* 开机提示音：音频就绪立刻响，不等网络/自检（用户按键后马上有反馈） */
    beep(1046, 100);
    vTaskDelay(pdMS_TO_TICKS(120));
    beep(1318, 150);
    battery_init();
    power_key_start();

    vTaskDelay(pdMS_TO_TICKS(20));
    selftest = button_pressed();

    if (!selftest) {
        mic_health_check();
    }

    if (selftest) {
        selftest_loop();
        return;
    }

    if (wifi_sta_connect() != ESP_OK) {
        ESP_LOGW(TAG, "联网未成功，仍会继续重连");
    }

    /* IP 定位放后台任务：不阻塞启动（缓存城市已可用，刷新后更准） */
    if (wifi_sta_connected()) {
        xTaskCreate(geo_refresh_task, "geo", 4096, NULL, 2, NULL);
    }

    ESP_LOGI(TAG, "准备就绪：说「你好，千问」或按住 BOOT 键（GPIO%d）说话", BOOT_BTN_GPIO);

    /* 预热识别连接：把 TLS 握手提前做完，首次触发就不用干等 */
    if (wifi_sta_connected()) {
        if (asr_prewarm() == ESP_OK) {
            ESP_LOGI(TAG, "语音服务连接已就绪");
        } else {
            ESP_LOGW(TAG, "语音服务预热失败，触发时会重试");
        }
    }

    /* SNTP 校时（东八区），供对话注入当前日期时间 */
    setenv("TZ", "CST-8", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_init();

    /* 启动设备自带网页后台（浏览器打开设备 IP 即可管理） */
    if (wifi_sta_connected()) {
        web_admin_start();
    }

    /* 离线唤醒初始化（失败则降级为仅按键） */
    if (wake_init() != ESP_OK) {
        ESP_LOGW(TAG, "离线唤醒不可用，仅支持按键触发");
    }

    /* 低电量语音提醒已按用户要求关闭（屏幕电量角标仍会黄字提示） */

    /* 等校时完成（最多 5 秒），打印结果便于确认 */
    for (int i = 0; i < 50 && time(NULL) < 1700000000; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (time(NULL) > 1700000000) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        ESP_LOGI(TAG, "校时成功：%d-%02d-%02d %02d:%02d",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    } else {
        ESP_LOGW(TAG, "校时未完成，日期类问题可能不准");
    }

    /* 语音就绪后再启动墨水屏显示任务（优先级 3，低于主任务） */
    xTaskCreate(epd_photo_task, "epd_photo", 6144, NULL, 3, NULL);
    /* 名言日历 / 饭点菜谱调度（优先级 2，更低，不影响语音） */
    if (display_content_start() != ESP_OK) {
        ESP_LOGE(TAG, "屏幕内容任务启动失败，屏幕将停留在开机照片");
    }
    xTaskCreate(watchdog_task, "wd", 4096, NULL, 1, NULL);

    /* 常开监听：读麦克风电平，空闲时喂唤醒检测，按键或唤醒词触发对话 */
    int chunk = wake_ready() ? wake_chunk_samples() : REC_CHUNK_SAMPLES;
    if (chunk <= 0 || chunk > REC_CHUNK_SAMPLES) {
        chunk = REC_CHUNK_SAMPLES;
    }
    static int16_t listen_pcm[REC_CHUNK_SAMPLES];

    while (true) {
        /* 电源键长按3秒：关机音效后断电 */
        if (power_take_shutdown()) {
            ESP_LOGI(TAG, "执行关机");
            wake_pause(true);
            beep(880, 120);
            vTaskDelay(pdMS_TO_TICKS(60));
            beep(660, 120);
            vTaskDelay(pdMS_TO_TICKS(60));
            beep(440, 220);
            vTaskDelay(pdMS_TO_TICKS(300));   /* 等尾音播完 */
            power_off();                      /* 不返回 */
        }
        /* 电源键双击：切换屏幕内容 */
        if (power_take_double()) {
            ESP_LOGI(TAG, "双击：切换屏幕内容");
            display_content_next();
        }
        /* 电源键长按3秒：显示后台二维码 */
        if (power_take_qr()) {
            ESP_LOGI(TAG, "长按：显示后台二维码");
            display_content_show_qr();
        }
        /* 电源键单击：等效唤醒，进入免提对话 */
        if (power_take_click()) {
            if (!wifi_sta_connected()) {
                wifi_sta_connect();
            }
            if (wifi_sta_connected()) {
                do_conversation(false);
                wake_pause(true);
                vTaskDelay(pdMS_TO_TICKS(600));
                wake_pause(false);
            } else {
                beep(300, 250);
            }
        }
        /* BOOT键：按住说话模式 */
        if (button_pressed()) {
            vTaskDelay(pdMS_TO_TICKS(BTN_DEBOUNCE_MS));
            if (button_pressed()) {
                ESP_LOGI(TAG, "按键触发对话");
                if (!wifi_sta_connected()) {
                    wifi_sta_connect();
                }
                if (wifi_sta_connected()) {
                    do_conversation(true);
                } else {
                    beep(300, 250);
                }
                while (button_pressed()) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                continue;
            }
        }

        int n = audio_board_record(listen_pcm, chunk);
        if (n > 0 && wake_ready() && n == chunk) {
            if (wake_feed(listen_pcm, n)) {
                ESP_LOGI(TAG, "检测到唤醒词「你好，千问」");
                if (!wifi_sta_connected()) {
                    wifi_sta_connect();
                }
                if (wifi_sta_connected()) {
                    do_conversation(false);
                    /* 播报刚结束，短暂暂停唤醒，避免喇叭尾音被当成唤醒词 */
                    wake_pause(true);
                    vTaskDelay(pdMS_TO_TICKS(600));
                    wake_pause(false);
                } else {
                    beep(300, 250);
                }
            }
        }
    }
}