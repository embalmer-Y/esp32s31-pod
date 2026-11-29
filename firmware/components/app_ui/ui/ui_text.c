/*
 * ui_text.c —— 界面的文本小工具(契约见 ui_text.h)
 */
#include "ui_text.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

void ui_text_cut(char *out, size_t cap, const char *src, int max_chars)
{
    if (src == NULL) src = "";
    size_t used = 0;
    int chars = 0;
    bool cut = false;
    for (const char *q = src; *q; ) {
        size_t len = 1;
        unsigned char b = (unsigned char)*q;
        if (b >= 0xF0) len = 4;
        else if (b >= 0xE0) len = 3;
        else if (b >= 0xC0) len = 2;
        if (q[len - 1] == 0) break;               /* 结尾不完整的多字节序列: 不要 */
        if (chars == max_chars || used + len + 4 >= cap) {   /* 字数到了, 或者缓冲放不下了 */
            cut = true;
            break;
        }
        memcpy(out + used, q, len);
        used += len;
        q += len;
        chars++;
    }
    if (cut) used += (size_t)snprintf(out + used, cap - used, "…");
    out[used] = 0;
}

void ui_text_time(char *out, size_t cap, uint32_t ms)
{
    if (ms == 0) {
        snprintf(out, cap, "--:--");
        return;
    }
    uint32_t s = (ms + 999) / 1000;
    snprintf(out, cap, "%02" PRIu32 ":%02" PRIu32, s / 60, s % 60);
}
