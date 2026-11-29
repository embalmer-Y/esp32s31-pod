/*
 * cli_xfer.c —— 数据块经 USB 送出(截屏 / 录音 / 抓取共用; 约定见 cli_internal.h)
 *
 * 按 base64 分行从 USB 送出去(电脑上用 tools/s31pod_console.py 收):
 *  - 数据直接走 USB-Serial/JTAG 驱动(usb_serial_jtag_write), 不走 stdout: stdout 还会镜像到
 *    UART0(115200 波特 = 11.5KB/s), 2026-11-28 实测那样传一张要 75 秒;
 *  - 每一行 base64 都是自足的一段(字节数是 3 的倍数), 中途夹进一条日志也只是丢那一小段;
 *  - 传的期间把日志关掉; 结尾带全部字节的校验和。
 * 只在控制台任务里调(状态没有加锁)。
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"

#include "cubecore.h"            /* cube_psram_static */

#include "cli_internal.h"

static const char XFER_B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
#define XFER_BUF     4096
static uint8_t *s_buf;                       /* CLI 任务独占; 懒分配落 PSRAM(不占内部 RAM, 也不占 8KB 的栈) */
static size_t   s_used;
static uint32_t s_sum;                       /* 全部字节之和(取低 16 位作校验和) */
static esp_log_level_t s_old_level;

/* 驱动的发送环形缓冲不大(默认配置只有几百字节), 一次写不进去这么多: 小块地写, 写不进就等 */
#define XFER_CHUNK   128
static uint32_t s_lost;                      /* 没发出去的字节数 */

static void xfer_flush(void)
{
    size_t sent = 0;
    while (sent < s_used) {
        size_t n = s_used - sent;
        if (n > XFER_CHUNK) n = XFER_CHUNK;
        int w = usb_serial_jtag_write_bytes(s_buf + sent, n, pdMS_TO_TICKS(2000));
        if (w <= 0) {
            s_lost += (uint32_t)(s_used - sent);
            break;
        }
        sent += (size_t)w;
    }
    s_used = 0;
}

bool cli_xfer_ready(void)
{
    return s_buf != NULL || cube_psram_static((void **)&s_buf, XFER_BUF) != NULL;
}

/* 一段字节 → base64, 攒进缓冲(缓冲快满就先发出去)。每次取 3 的倍数个字节, 行内自足 */
static void xfer_b64(const uint8_t *p, size_t n)
{
    char line[81];
    if (!cli_xfer_ready()) {
        s_sum += 0xFF;                       /* 发不出去: 校验和对不上, 电脑端会报错 */
        return;
    }
    for (size_t i = 0; i < n; i++) s_sum += p[i];
    while (n > 0) {
        size_t take = (n < 57) ? n : 57;          /* 57 字节 → 76 个字符 */
        size_t o = 0;
        for (size_t i = 0; i < take; i += 3) {
            uint32_t v = (uint32_t)p[i] << 16;
            if (i + 1 < take) v |= (uint32_t)p[i + 1] << 8;
            if (i + 2 < take) v |= p[i + 2];
            line[o++] = XFER_B64[(v >> 18) & 63];
            line[o++] = XFER_B64[(v >> 12) & 63];
            line[o++] = (i + 1 < take) ? XFER_B64[(v >> 6) & 63] : '=';
            line[o++] = (i + 2 < take) ? XFER_B64[v & 63] : '=';
        }
        line[o++] = '\n';
        if (s_used + o > XFER_BUF) xfer_flush();
        memcpy(s_buf + s_used, line, o);
        s_used += o;
        p += take;
        n -= take;
    }
}

void cli_xfer_begin(const char *tag, const char *info)
{
    s_sum = 0;
    s_used = 0;
    s_lost = 0;
    s_old_level = esp_log_level_get("*");
    esp_log_level_set("*", ESP_LOG_NONE);
    fflush(stdout);
    printf("%s-BEGIN %s\n", tag, info);
    fflush(stdout);
}

void cli_xfer_data(const void *p, size_t n)
{
    xfer_b64((const uint8_t *)p, n);
}

void cli_xfer_end(const char *tag)
{
    xfer_flush();
    esp_log_level_set("*", s_old_level);
    printf("%s-END %u\n", tag, (unsigned)(s_sum & 0xFFFF));
}

uint32_t cli_xfer_lost(void)
{
    return s_lost;
}
