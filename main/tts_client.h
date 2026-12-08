#pragma once

#include <stddef.h>
#include "esp_err.h"

/* 把文字合成语音并从喇叭播放（阻塞到播完） */
esp_err_t tts_speak(const char *text);