/*
 * 每日歌曲推荐：大模型推荐 → iTunes 公开接口取专辑封面 → 按天缓存到 TF 卡。
 * 缓存文件 /sdcard/music.json（含日期），封面 /sdcard/music_cover.jpg。
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"

#include "music_rec.h"
#include "llm_client.h"

static const char *TAG = "music";

static const struct { const char *t, *a, *al; } SONGS[] = {
    {"晴天", "周杰伦", "叶惠美 · 2003"},
    {"那些花儿", "朴树", "我去2000年 · 1999"},
    {"海阔天空", "Beyond", "乐与怒 · 1993"},
    {"红豆", "王菲", "唱游 · 1998"},
    {"后来", "刘若英", "我等你 · 2000"},
    {"平凡之路", "朴树", "猎户星座 · 2017"},
    {"成都", "赵雷", "无法长大 · 2016"},
    {"夜空中最亮的星", "逃跑计划", "世界 · 2011"},
    {"光阴的故事", "罗大佑", "之乎者也 · 1982"},
    {"同桌的你", "老狼", "恋恋风尘 · 1995"},
    {"稻香", "周杰伦", "魔杰座 · 2008"},
    {"十年", "陈奕迅", "黑·白·灰 · 2003"},
    {"小幸运", "田馥甄", "我的少女时代 · 2015"},
    {"起风了", "买辣椒也用券", "起风了 · 2017"},
    {"漂洋过海来看你", "娃娃", "大雨 · 1991"},
    {"月亮代表我的心", "邓丽君", "岛国之情歌第四集 · 1977"},
    {"Yesterday", "The Beatles", "Help! · 1965"},
    {"Hey Jude", "The Beatles", "Hey Jude · 1968"},
    {"Let It Be", "The Beatles", "Let It Be · 1970"},
    {"Hotel California", "Eagles", "Hotel California · 1976"},
    {"My Heart Will Go On", "Celine Dion", "Let's Talk About Love · 1997"},
    {"Imagine", "John Lennon", "Imagine · 1971"},
    {"What a Wonderful World", "Louis Armstrong", "What a Wonderful World · 1968"},
    {"Take Me Home, Country Roads", "John Denver", "Poems, Prayers & Promises · 1971"},
};
#define N_SONGS (int)(sizeof(SONGS)/sizeof(SONGS[0]))
static int s_song_offset = 0;

#define META_PATH  "/sdcard/music.json"
#define COVER_DIR  "/sdcard/music"
#define COVER_PATH "/sdcard/music/cover.jpg"

typedef struct { uint8_t *buf; int len; int cap; } rbuf_t;

static esp_err_t on_data(esp_http_client_event_t *evt)
{
    rbuf_t *rb = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rb &&
        rb->len + evt->data_len < rb->cap) {
        memcpy(rb->buf + rb->len, evt->data, evt->data_len);
        rb->len += evt->data_len;
    }
    return ESP_OK;
}

const char *music_rec_cover_path(void)
{
    return COVER_PATH;
}

static void jstr(cJSON *o, const char *k, char *dst, size_t cap)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsString(v)) {
        strlcpy(dst, v->valuestring, cap);
    }
}

/* 读缓存：日期匹配今天才有效 */
static bool load_cache(int yday, music_rec_t *out)
{
    FILE *f = fopen(META_PATH, "rb");
    if (!f) {
        return false;
    }
    char *txt = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!txt) {
        fclose(f);
        return false;
    }
    size_t n = fread(txt, 1, 4095, f);
    fclose(f);
    txt[n] = '\0';
    cJSON *r = cJSON_Parse(txt);
    free(txt);
    if (!r) {
        return false;
    }
    cJSON *d = cJSON_GetObjectItem(r, "yday");
    cJSON *v = cJSON_GetObjectItem(r, "v");
    cJSON *o = cJSON_GetObjectItem(r, "off");
    bool ok = cJSON_IsNumber(d) && (int)d->valuedouble == yday &&
              cJSON_IsNumber(v) && (int)v->valuedouble == 3 &&
              cJSON_IsNumber(o) && (int)o->valuedouble == s_song_offset;
    if (ok) {
        memset(out, 0, sizeof(*out));
        jstr(r, "title", out->title, sizeof(out->title));
        jstr(r, "artist", out->artist, sizeof(out->artist));
        jstr(r, "album", out->album, sizeof(out->album));
        jstr(r, "reason", out->reason, sizeof(out->reason));
        jstr(r, "lyric", out->lyric, sizeof(out->lyric));
        cJSON *hc = cJSON_GetObjectItem(r, "cover");
        out->has_cover = cJSON_IsTrue(hc);
        ok = out->title[0] != '\0';
    }
    cJSON_Delete(r);
    return ok;
}

static void save_cache(int yday, const music_rec_t *m)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "v", 3);
    cJSON_AddNumberToObject(r, "off", s_song_offset);
    cJSON_AddNumberToObject(r, "yday", yday);
    cJSON_AddStringToObject(r, "title", m->title);
    cJSON_AddStringToObject(r, "artist", m->artist);
    cJSON_AddStringToObject(r, "album", m->album);
    cJSON_AddStringToObject(r, "reason", m->reason);
    cJSON_AddStringToObject(r, "lyric", m->lyric);
    cJSON_AddBoolToObject(r, "cover", m->has_cover);
    char *txt = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!txt) {
        return;
    }
    FILE *f = fopen(META_PATH, "wb");
    if (f) {
        fwrite(txt, 1, strlen(txt), f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    cJSON_free(txt);
}

/* iTunes 搜索取封面 URL（artworkUrl100 换成 300x300） */
static bool itunes_cover_url(const char *term, char *url, size_t cap)
{
    char q[256];
    /* 简单 URL 编码：空格转 %20，其余非 ASCII 转 %XX */
    int qi = 0;
    for (const unsigned char *p = (const unsigned char *)term; *p && qi < 200; p++) {
        if (*p == ' ') {
            qi += snprintf(q + qi, sizeof(q) - qi, "%%20");
        } else if (*p < 0x80 && *p != '&' && *p != '?' && *p != '#') {
            q[qi++] = *p;
        } else {
            qi += snprintf(q + qi, sizeof(q) - qi, "%%%02X", *p);
        }
    }
    q[qi] = '\0';
    rbuf_t rb = { .buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM), .len = 0, .cap = 16384 };
    if (!rb.buf) {
        return false;
    }
    bool ok = false;
    /* cn 目录不全（欧美老歌常缺），搜不到回退 us */
    const char *countries[2] = {"cn", "us"};
    for (int ci = 0; ci < 2 && !ok; ci++) {
        char full[512];
        snprintf(full, sizeof(full),
                 "https://itunes.apple.com/search?term=%s&media=music&limit=1&country=%s",
                 q, countries[ci]);
        rb.len = 0;
        esp_http_client_config_t cfg = {
            .url = full,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = on_data,
            .user_data = &rb,
            .timeout_ms = 15000,
            .buffer_size = 4096,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        esp_err_t err = esp_http_client_perform(c);
        int status = esp_http_client_get_status_code(c);
        esp_http_client_cleanup(c);
        if (err != ESP_OK || status != 200) {
            ESP_LOGW(TAG, "iTunes %s 区: err=%s status=%d", countries[ci],
                     esp_err_to_name(err), status);
            continue;
        }
        rb.buf[rb.len] = '\0';
        cJSON *r = cJSON_Parse((char *)rb.buf);
        if (r) {
            cJSON *res = cJSON_GetObjectItem(r, "results");
            cJSON *it = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : NULL;
            cJSON *aw = it ? cJSON_GetObjectItem(it, "artworkUrl100") : NULL;
            if (cJSON_IsString(aw)) {
                strlcpy(url, aw->valuestring, cap);
                char *p = strstr(url, "100x100bb");
                if (p) {
                    memcpy(p, "300x300bb", 9);   /* 等长替换 */
                }
                ok = true;
                ESP_LOGI(TAG, "iTunes %s 区命中封面", countries[ci]);
            }
            cJSON_Delete(r);
        }
    }
    free(rb.buf);
    return ok;
}

static bool download_cover(const char *url)
{
    rbuf_t rb = { .buf = heap_caps_malloc(300 * 1024, MALLOC_CAP_SPIRAM), .len = 0, .cap = 300 * 1024 };
    if (!rb.buf) {
        return false;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = on_data,
        .user_data = &rb,
        .timeout_ms = 20000,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    esp_err_t err = ESP_FAIL;
    int status = 0;
    for (int try = 0; try < 2; try++) {
        rb.len = 0;
        err = esp_http_client_perform(c);
        status = esp_http_client_get_status_code(c);
        if (err == ESP_OK && status == 200 && rb.len > 2000) {
            break;
        }
        ESP_LOGW(TAG, "封面下载第%d次: err=%s status=%d len=%d", try + 1,
                 esp_err_to_name(err), status, rb.len);
    }
    esp_http_client_cleanup(c);
    bool ok = false;
    if (err == ESP_OK && status == 200 && rb.len > 2000) {
        mkdir(COVER_DIR, 0775);
        FILE *f = fopen(COVER_PATH, "wb");
        if (f) {
            ok = fwrite(rb.buf, 1, rb.len, f) == (size_t)rb.len;
            fflush(f);
            fsync(fileno(f));
            fclose(f);
        }
    }
    free(rb.buf);
    ESP_LOGI(TAG, "封面下载 %s（%d 字节）", ok ? "成功" : "失败", rb.len);
    return ok;
}

static esp_err_t music_get_impl(music_rec_t *out, bool use_cache)
{
    memset(out, 0, sizeof(*out));
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    if (use_cache && load_cache(tm.tm_yday, out)) {
        /* 旧版封面在卡根目录会混进照片列表：迁移到独立目录 */
        struct stat st;
        if (stat("/sdcard/music_cover.jpg", &st) == 0) {
            mkdir(COVER_DIR, 0775);
            if (rename("/sdcard/music_cover.jpg", COVER_PATH) == 0) {
                ESP_LOGI(TAG, "旧封面已迁移到 music/ 目录");
            }
        }
        ESP_LOGI(TAG, "使用今日缓存: %s - %s", out->artist, out->title);
        return ESP_OK;
    }

    /* 曲库按天轮换＋双击偏移 */
    const int idx = (tm.tm_yday + s_song_offset) % N_SONGS;
    strlcpy(out->title, SONGS[idx].t, sizeof(out->title));
    strlcpy(out->artist, SONGS[idx].a, sizeof(out->artist));
    strlcpy(out->album, SONGS[idx].al, sizeof(out->album));

    /* 推荐语交给大模型（只写文案，不编歌名） */
    char *buf = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM);
    if (buf) {
        char user[160];
        snprintf(user, sizeof(user), "为歌曲《%s》（%s）写推荐语", out->title, out->artist);
        if (llm_generate(
                "你是音乐编辑。只输出JSON，不要解释，格式："
                "{\"reason\":\"40到60字推荐语，口语化有温度，结合歌曲意境\","
                "\"lyric\":\"这首歌里最打动人的真实歌词一句，不超过30字\"}。",
                user, buf, 1024, 300) == ESP_OK) {
            char *js = strchr(buf, '{');
            cJSON *r = js ? cJSON_Parse(js) : NULL;
            if (r) {
                jstr(r, "reason", out->reason, sizeof(out->reason));
                jstr(r, "lyric", out->lyric, sizeof(out->lyric));
                cJSON_Delete(r);
            }
        }
        free(buf);
    }
    if (!out->reason[0]) {
        strlcpy(out->reason, "一首值得循环的老歌，旋律里藏着故事。", sizeof(out->reason));
    }

    /* 封面：搜索词＝歌手＋歌名 */
    char term[160], url[400];
    snprintf(term, sizeof(term), "%s %s", out->artist, out->title);
    if (itunes_cover_url(term, url, sizeof(url))) {
        out->has_cover = download_cover(url);
    }
    save_cache(tm.tm_yday, out);
    ESP_LOGI(TAG, "今日推荐: %s - %s（封面%d）", out->artist, out->title, out->has_cover);
    return ESP_OK;
}

esp_err_t music_rec_get(music_rec_t *out)
{
    return music_get_impl(out, true);
}

esp_err_t music_rec_next(music_rec_t *out)
{
    s_song_offset = (s_song_offset + 1) % N_SONGS;
    return music_get_impl(out, false);
}
