/*
 * 日志落盘：esp_log vprintf 钩子 → PSRAM 环形缓冲 → TF 卡文件
 * 早期日志（挂载前）先存内存，挂载后补写，死机前的日志也能留在卡里。
 */
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "sd_log.h"

#define RING_SIZE   (24 * 1024)
#define FILE_MAX    (512 * 1024)
#define LOG_PATH    "/sdcard/voice_log.txt"
#define OLD_PATH    "/sdcard/voice_log.old"

static char *s_ring;
static int s_head = 0;      /* 写位置 */
static int s_used = 0;      /* 已存字节 */
static FILE *s_file;
static SemaphoreHandle_t s_lock;
static vprintf_like_t s_prev;
static long s_file_size = 0;
static bool s_inited = false;

static void ring_put(const char *data, int len)
{
    if (!s_ring || len <= 0) {
        return;
    }
    if (len > RING_SIZE) {
        data += len - RING_SIZE;
        len = RING_SIZE;
    }
    for (int i = 0; i < len; i++) {
        s_ring[s_head] = data[i];
        s_head = (s_head + 1) % RING_SIZE;
    }
    s_used += len;
    if (s_used > RING_SIZE) {
        s_used = RING_SIZE;
    }
}

static void rotate_if_needed(void)
{
    if (s_file_size < FILE_MAX) {
        return;
    }
    fclose(s_file);
    s_file = NULL;
    rename(LOG_PATH, OLD_PATH);   /* 覆盖旧备份 */
    s_file = fopen(LOG_PATH, "w");
    s_file_size = 0;
}

static int log_vprintf(const char *fmt, va_list args)
{
    /* 串口输出照常 */
    va_list copy;
    va_copy(copy, args);
    int n = s_prev ? s_prev(fmt, copy) : vprintf(fmt, copy);
    va_end(copy);

    if (!s_inited || n <= 0) {
        return n;
    }
    static char line[384];   /* 静态：避免每条日志占用调用方栈 */
    int m = vsnprintf(line, sizeof(line), fmt, args);
    if (m <= 0) {
        return n;
    }
    if (m > (int)sizeof(line) - 1) {
        m = sizeof(line) - 1;
    }
    /* 非阻塞：拿不到锁就只写内存环，绝不阻塞日志调用方
     * （日志可能来自 Wi-Fi/驱动等高优先级上下文） */
    bool locked = (s_lock && xSemaphoreTake(s_lock, 0) == pdTRUE);
    ring_put(line, m);
    if (s_file) {
        rotate_if_needed();
        if (s_file) {
            fwrite(line, 1, m, s_file);
            fflush(s_file);
            fsync(fileno(s_file));   /* FATFS: 仅 fflush 不落盘，必须 fsync */
            s_file_size += m;
        }
    }
    if (locked) {
        xSemaphoreGive(s_lock);
    }
    return n;
}

esp_err_t sd_log_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_ring = heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        return ESP_ERR_NO_MEM;
    }
    s_lock = xSemaphoreCreateMutex();
    s_prev = esp_log_set_vprintf(log_vprintf);
    s_inited = true;
    return ESP_OK;
}

esp_err_t sd_log_attach_file(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_file) {
        return ESP_OK;
    }
    /* 卡是否挂载：用挂载点目录判断，而不是日志文件本身
     * （首次运行日志文件不存在，旧逻辑会因此永远建不出文件） */
    struct stat dst;
    if (stat("/sdcard", &dst) != 0) {
        return ESP_ERR_NOT_FOUND;   /* 卡未挂载，静默降级 */
    }
    struct stat st;
    bool exists = (stat(LOG_PATH, &st) == 0);
    if (!exists) {
        s_file = fopen(LOG_PATH, "w");
        s_file_size = 0;
        if (!s_file) {
            return ESP_FAIL;
        }
    } else if (st.st_size > FILE_MAX) {
        rename(LOG_PATH, OLD_PATH);
        s_file = fopen(LOG_PATH, "w");
        s_file_size = 0;
    } else {
        s_file = fopen(LOG_PATH, "a");
        s_file_size = st.st_size;
    }
    if (!s_file) {
        return ESP_FAIL;
    }

    /* 补写挂载前缓冲的早期日志 */
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_used > 0) {
            int start = (s_head - s_used + RING_SIZE) % RING_SIZE;
            int first = RING_SIZE - start;
            if (first > s_used) {
                first = s_used;
            }
            fwrite(s_ring + start, 1, first, s_file);
            if (s_used > first) {
                fwrite(s_ring, 1, s_used - first, s_file);
            }
            fputc('\n', s_file);
            fflush(s_file);
            fsync(fileno(s_file));
            s_file_size += s_used + 1;
            s_used = 0;
        }
        const char *mark = "==== 日志已落盘 TF 卡 ====\n";
        fwrite(mark, 1, strlen(mark), s_file);
        fflush(s_file);
        fsync(fileno(s_file));
        s_file_size += strlen(mark);
        xSemaphoreGive(s_lock);
    }
    /* 直接打印当前文件大小，便于确认写入是否生效 */
    struct stat st2;
    long real = (stat(LOG_PATH, &st2) == 0) ? (long)st2.st_size : -1;
    ESP_LOGI("sdlog", "attach 完成: 计数=%ld 实际文件=%ld", s_file_size, real);
    return ESP_OK;
}