/*
 * ui_qr_draw.c —— 二维码模块位图 → RGB565 画布缓冲(契约见 ui_qr_draw.h)
 */
#include "ui_qr_draw.h"

#include <stdbool.h>
#include <stddef.h>

#define QR_WHITE 0xFFFF
#define QR_BLACK 0x0000

/* RGB565 下全白 / 全黑的两种字节序取值相同, 所以不用管 flush 时的字节交换 */

void ui_qr_draw(uint16_t *buf_rgb565, int canvas_px, const uint8_t *bits, int n, int px)
{
    if (buf_rgb565 == NULL || canvas_px <= 0) return;
    if (bits == NULL || n <= 0) px = 0;
    if (px > 0 && n * px > canvas_px) px = (canvas_px - 12) / n;    /* 放不下: 缩小模块 */
    if (px <= 0) {                                                   /* 没有码: 整张铺白 */
        for (int i = 0; i < canvas_px * canvas_px; i++) buf_rgb565[i] = QR_WHITE;
        return;
    }
    int off = (canvas_px - n * px) / 2;                              /* 码居中 */
    for (int y = 0; y < canvas_px; y++) {
        /* 模块坐标; 落在白边里 = -1。注意 C 的整数除法向零截断: 负数不能直接除 */
        int dy = y - off;
        int my = (dy >= 0) ? dy / px : -1;
        for (int x = 0; x < canvas_px; x++) {
            int dx = x - off;
            int mx = (dx >= 0) ? dx / px : -1;
            bool black = false;
            if (mx >= 0 && my >= 0 && mx < n && my < n) {
                int i = my * n + mx;
                black = ((bits[i >> 3] >> (7 - (i & 7))) & 1) != 0;
            }
            buf_rgb565[(int64_t)y * canvas_px + x] = black ? QR_BLACK : QR_WHITE;
        }
    }
}
