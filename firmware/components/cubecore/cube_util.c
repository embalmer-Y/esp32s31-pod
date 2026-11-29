/*
 * cube_util.c —— 小工具(说明见 cube_util.h)
 */
#include "cube_util.h"

#include <string.h>

void cube_wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

int cube_utf8_seq_len(const char *p, size_t left)
{
    const unsigned char *u = (const unsigned char *)p;
    if (left == 0) return 0;
    if (u[0] < 0x80) return 1;
    int n;
    uint32_t cp;
    uint32_t lo;
    if ((u[0] & 0xE0) == 0xC0)      { n = 2; cp = u[0] & 0x1Fu; lo = 0x80u; }
    else if ((u[0] & 0xF0) == 0xE0) { n = 3; cp = u[0] & 0x0Fu; lo = 0x800u; }
    else if ((u[0] & 0xF8) == 0xF0) { n = 4; cp = u[0] & 0x07u; lo = 0x10000u; }
    else return 0;                              /* 续字节打头, 或 0xF8 以上 */
    if (left < (size_t)n) return 0;
    for (int i = 1; i < n; i++) {
        if ((u[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (u[i] & 0x3Fu);
    }
    if (cp < lo) return 0;                      /* 过长编码 */
    if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;   /* 代理区 */
    if (cp > 0x10FFFFu) return 0;
    return n;
}

size_t cube_utf8_copy(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return 0;
    if (src == NULL) {
        dst[0] = 0;
        return 0;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        /* 截断点落在一个多字节字符中间: 退到这个字符的起点(它的第一个字节不是续字节) */
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
    return n;
}
