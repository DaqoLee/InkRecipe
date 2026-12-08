#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

/* 发送用户这句话，取回模型回复。内部维护最近几轮对话上下文 */
esp_err_t llm_chat(const char *user_text, char *reply, size_t reply_size);

/* 清空对话上下文 */
void llm_reset_history(void);
/* 供网页后台查看最近对话记录 */
int llm_history_count(void);
bool llm_history_get(int idx, char *user, size_t user_cap, char *assistant, size_t asst_cap);

/* 通用文本生成（显示内容用）：自定义 system prompt + max_tokens，不带对话历史 */
esp_err_t llm_generate(const char *system_prompt, const char *user_text,
                       char *out, size_t out_size, int max_tokens);
