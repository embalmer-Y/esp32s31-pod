/*
 * ui_dither.c —— 带抖动的竖向渐变(说明见 ui_dither.h)
 */
#include <stddef.h>

#include "ui_dither.h"

/* 8×8 Bayer 有序抖动表(值 0 ~ 63) */
static const uint8_t k_bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
};

static inline uint8_t quant_plain(int v, int levels)
{
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (uint8_t)((v * (levels - 1) + 127) / 255 * 255 / (levels - 1));
}

/* 带抖动的量化: d = 本像素的抖动值(0 ~ 63)。理想刻度(小数)加上 [-0.5, +0.5) 刻度的偏移后取整 */
static inline uint8_t quant_dither(int v, int levels, int d)
{
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    /* 理想刻度 × 256(Q8 定点): v * (levels-1) / 255 * 256; 抖动偏移 × 256: (d - 31.5) / 64 * 256 = (2d - 63) * 2 */
    int q = (v * (levels - 1) * 256 + 127) / 255 + (2 * d - 63) * 2;
    int level = (q + 128) >> 8;
    if (level < 0) level = 0;
    if (level >= levels) level = levels - 1;
    return (uint8_t)(level * 255 / (levels - 1));
}

uint16_t ui_dither_rgb565(uint32_t hex)
{
    return (uint16_t)((quant_plain((int)((hex >> 16) & 0xFF), 32) >> 3) << 11 |
                      (quant_plain((int)((hex >> 8) & 0xFF), 64) >> 2) << 5 |
                      (quant_plain((int)(hex & 0xFF), 32) >> 3));
}

/* 像素 (x, y) 是否落在宽 w、高 h、圆角 r 的圆角矩形里。
 * 圆角矩形占 [0, w] × [0, h](像素边界坐标), 四个圆角的弧心在 (r, r) 等处、半径 r; 像素中心在 (x+0.5, y+0.5)。
 * 全部乘 2 用整数算: 中心坐标 ×2 = 2x+1, 弧心坐标 ×2 夹在 [2r, 2w-2r] 里 */
static int in_rounded(int x, int y, int w, int h, int r)
{
    if (r <= 0) return 1;
    int fx = 2 * x + 1, fy = 2 * y + 1;
    int cx = fx < 2 * r ? 2 * r : (fx > 2 * w - 2 * r ? 2 * w - 2 * r : fx);
    int cy = fy < 2 * r ? 2 * r : (fy > 2 * h - 2 * r ? 2 * h - 2 * r : fy);
    int dx = fx - cx;
    int dy = fy - cy;
    return dx * dx + dy * dy <= 4 * r * r;
}

uint16_t ui_dither_pixel(uint32_t c_top, uint32_t c_bot, int t255, int x, int y)
{
    if (t255 < 0) t255 = 0;
    if (t255 > 255) t255 = 255;
    int r = (int)((c_top >> 16) & 0xFF) + ((int)((c_bot >> 16) & 0xFF) - (int)((c_top >> 16) & 0xFF)) * t255 / 255;
    int g = (int)((c_top >> 8) & 0xFF) + ((int)((c_bot >> 8) & 0xFF) - (int)((c_top >> 8) & 0xFF)) * t255 / 255;
    int b = (int)(c_top & 0xFF) + ((int)(c_bot & 0xFF) - (int)(c_top & 0xFF)) * t255 / 255;
    int d = k_bayer8[(y & 7) * 8 + (x & 7)];
    return (uint16_t)((quant_dither(r, 32, d) >> 3) << 11 |
                      (quant_dither(g, 64, d) >> 2) << 5 |
                      (quant_dither(b, 32, d) >> 3));
}

void ui_dither_vgradient(uint16_t *dst, int w, int h, int stride,
                         uint32_t c_top, uint32_t c_bot, int radius, uint32_t corner_bg)
{
    if (dst == NULL || w <= 0 || h <= 0 || stride < w) return;
    int r0 = (int)((c_top >> 16) & 0xFF), g0 = (int)((c_top >> 8) & 0xFF), b0 = (int)(c_top & 0xFF);
    int r1 = (int)((c_bot >> 16) & 0xFF), g1 = (int)((c_bot >> 8) & 0xFF), b1 = (int)(c_bot & 0xFF);
    uint16_t bg = ui_dither_rgb565(corner_bg);
    for (int y = 0; y < h; y++) {
        /* 这一行在渐变上的位置: 0 ~ 255(两端刚好是 c_top / c_bot) */
        int t = (h > 1) ? y * 255 / (h - 1) : 0;
        int cr = r0 + (r1 - r0) * t / 255;
        int cg = g0 + (g1 - g0) * t / 255;
        int cb = b0 + (b1 - b0) * t / 255;
        uint16_t *row = dst + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            if (!in_rounded(x, y, w, h, radius)) {
                row[x] = bg;
                continue;
            }
            int d = k_bayer8[(y & 7) * 8 + (x & 7)];
            row[x] = (uint16_t)((quant_dither(cr, 32, d) >> 3) << 11 |
                                (quant_dither(cg, 64, d) >> 2) << 5 |
                                (quant_dither(cb, 32, d) >> 3));
        }
    }
}
