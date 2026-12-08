#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    char title[64];
    char artist[64];
    char album[96];
    char reason[220];
    char lyric[160];
    bool has_cover;      /* 封面已存 /sdcard/music_cover.jpg */
} music_rec_t;

/* 取今日歌曲推荐（按天缓存：TF 卡 music.json＋封面）。
 * 无缓存时：大模型推荐 → iTunes 公开接口取封面。全程阻塞，调用者任务需大栈。 */
esp_err_t music_rec_get(music_rec_t *out);

/* 封面文件路径（has_cover 时有效） */
const char *music_rec_cover_path(void);

/* 换一首：曲库索引+1，重新取封面与推荐语（双击换歌用） */
esp_err_t music_rec_next(music_rec_t *out);
