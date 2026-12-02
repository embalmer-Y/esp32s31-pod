/*
 * ui_icons.c —— 还在手画的两个像素图形(说明见 ui_icons.h): "正在播放"的音柱、主页的大号日期数字
 */
#include <stdbool.h>
#include <stddef.h>

#include "ui_icons.h"

/* 图标内的归一化坐标(0..1): 点 (u, v) 在不在图形里 */
static bool in_rect(float u, float v, float x0, float y0, float x1, float y1)
{
    return u >= x0 && u < x1 && v >= y0 && v < y1;
}

static bool in_circle(float u, float v, float cx, float cy, float r)
{
    float dx = u - cx;
    float dy = v - cy;
    return dx * dx + dy * dy <= r * r;
}

static bool in_rrect(float u, float v, float x0, float y0, float x1, float y1, float r)
{
    if (u < x0 || u >= x1 || v < y0 || v >= y1) return false;
    float cx = (u < x0 + r) ? (x0 + r) : ((u > x1 - r) ? (x1 - r) : u);
    float cy = (v < y0 + r) ? (y0 + r) : ((v > y1 - r) ? (y1 - r) : v);
    return in_circle(u, v, cx, cy, r);
}

/* 点 (u, v) 到线段 (x0, y0)-(x1, y1) 的距离 <= r(胶囊线段) */
static bool in_capsule(float u, float v, float x0, float y0, float x1, float y1, float r)
{
    float vx = x1 - x0;
    float vy = y1 - y0;
    float wx = u - x0;
    float wy = v - y0;
    float len2 = vx * vx + vy * vy;
    float t = (len2 > 0.0f) ? ((wx * vx + wy * vy) / len2) : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float px = x0 + t * vx;
    float py = y0 + t * vy;
    return in_circle(u, v, px, py, r);
}

static bool in_icon(ui_icon_t icon, float u, float v)
{
    (void)icon;
    /* 音柱: 三根高矮不一的竖条(左中 / 中高 / 右矮) */
    return in_rect(u, v, 0.18f, 0.28f, 0.33f, 0.72f) ||
           in_rect(u, v, 0.43f, 0.10f, 0.58f, 0.90f) ||
           in_rect(u, v, 0.68f, 0.38f, 0.83f, 0.62f);
}

static void unpack(uint16_t c, int *r, int *g, int *b)
{
    *r = (c >> 11) & 0x1F;
    *g = (c >> 5) & 0x3F;
    *b = c & 0x1F;
}

/* 把图标画到 buf 上: 图形里是前景色 fg, 其余是背景色 bg; 边缘 2×2 超采样 */
static void icon_draw(uint16_t *buf, int size, ui_icon_t icon, uint16_t fg, uint16_t bg)
{
    if (buf == NULL || size <= 0) return;
    int fr, fgc, fb, br, bgc, bb;
    unpack(fg, &fr, &fgc, &fb);
    unpack(bg, &br, &bgc, &bb);
    for (int j = 0; j < size; j++) {
        for (int i = 0; i < size; i++) {
            /* 每个像素取 4 个子采样点, 数有几个落在图形里 */
            int hit = 0;
            for (int sj = 0; sj < 2; sj++) {
                for (int si = 0; si < 2; si++) {
                    float u = ((float)i + 0.25f + 0.5f * si) / (float)size;
                    float v = ((float)j + 0.25f + 0.5f * sj) / (float)size;
                    if (in_icon(icon, u, v)) hit++;
                }
            }
            int r = (br * (4 - hit) + fr * hit) / 4;
            int g = (bgc * (4 - hit) + fgc * hit) / 4;
            int b = (bb * (4 - hit) + fb * hit) / 4;
            buf[j * size + i] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

void ui_icon_draw(uint16_t *buf, int size, ui_icon_t icon, uint16_t fg, uint16_t bg)
{
    icon_draw(buf, size, icon, fg, bg);
}

/* ==================== 大号圆头粗线数字(0..99, 2×2 超采样) ====================
 * 单字归一化框: u in [0, 0.64], v in [0, 1.0], 笔画半径 sr = 0.076(高 56px 时线宽约 8.5px)。
 * 全解析几何(无 libm 依赖), 边缘平滑圆润。 */

static bool in_ring(float u, float v, float cx, float cy, float R, float sr)
{
    float dx = u - cx;
    float dy = v - cy;
    float d2 = dx * dx + dy * dy;
    float r_in = R - sr;
    float r_out = R + sr;
    return d2 >= r_in * r_in && d2 <= r_out * r_out;
}

static bool in_digit(int d, float u, float v)
{
    const float sr = 0.076f;
    if (u < 0.0f || u > 0.64f || v < 0.0f || v > 1.0f) return false;
    switch (d) {
    case 0:
        return in_rrect(u, v, 0.044f, 0.074f, 0.596f, 0.926f, 0.276f) &&
               !in_rrect(u, v, 0.196f, 0.226f, 0.444f, 0.774f, 0.124f);
    case 1:
        return in_capsule(u, v, 0.35f, 0.15f, 0.35f, 0.85f, sr) ||
               in_capsule(u, v, 0.18f, 0.28f, 0.35f, 0.15f, sr) ||
               in_capsule(u, v, 0.18f, 0.85f, 0.50f, 0.85f, sr);
    case 2:
        return (in_ring(u, v, 0.32f, 0.33f, 0.18f, sr) &&
                (v <= 0.35f || (u >= 0.32f && v <= 0.44f))) ||
               in_circle(u, v, 0.14f, 0.35f, sr) ||
               in_capsule(u, v, 0.485f, 0.42f, 0.13f, 0.85f, sr) ||
               in_capsule(u, v, 0.13f, 0.85f, 0.52f, 0.85f, sr);
    case 3:
        return (in_ring(u, v, 0.31f, 0.32f, 0.17f, sr) && (u >= 0.26f || v <= 0.22f)) ||
               in_circle(u, v, 0.17f, 0.22f, sr) ||
               in_capsule(u, v, 0.27f, 0.49f, 0.34f, 0.49f, sr) ||
               (in_ring(u, v, 0.31f, 0.675f, 0.185f, sr) && (u >= 0.25f || v >= 0.77f)) ||
               in_circle(u, v, 0.16f, 0.77f, sr);
    case 4:
        return in_capsule(u, v, 0.41f, 0.15f, 0.11f, 0.64f, sr) ||
               in_capsule(u, v, 0.11f, 0.64f, 0.53f, 0.64f, sr) ||
               in_capsule(u, v, 0.41f, 0.15f, 0.41f, 0.85f, sr);
    case 5:
        return in_capsule(u, v, 0.17f, 0.15f, 0.49f, 0.15f, sr) ||
               in_capsule(u, v, 0.17f, 0.15f, 0.15f, 0.47f, sr) ||
               in_capsule(u, v, 0.15f, 0.47f, 0.31f, 0.46f, sr) ||
               (in_ring(u, v, 0.31f, 0.66f, 0.20f, sr) && (u >= 0.24f || v >= 0.76f)) ||
               in_circle(u, v, 0.14f, 0.77f, sr);
    case 6:
        return in_ring(u, v, 0.32f, 0.66f, 0.19f, sr) ||
               in_capsule(u, v, 0.135f, 0.61f, 0.36f, 0.15f, sr) ||
               in_capsule(u, v, 0.36f, 0.15f, 0.44f, 0.15f, sr);
    case 7:
        return in_capsule(u, v, 0.13f, 0.15f, 0.51f, 0.15f, sr) ||
               in_capsule(u, v, 0.51f, 0.15f, 0.24f, 0.85f, sr);
    case 8:
        return in_ring(u, v, 0.32f, 0.32f, 0.17f, sr) ||
               in_ring(u, v, 0.32f, 0.665f, 0.195f, sr);
    case 9:
        return in_digit(6, 0.64f - u, 1.0f - v);
    default:
        return false;
    }
}

void ui_digits_draw_grad(uint16_t *buf, int w, int h, int value,
                         uint16_t fg, uint16_t bg_top, uint16_t bg_bot)
{
    if (buf == NULL || w <= 0 || h <= 0) return;
    if (value < 0) value = 0;
    if (value > 99) value = 99;

    int digits[2];
    int nd = 1;
    if (value >= 10) {
        digits[0] = value / 10;
        digits[1] = value % 10;
        nd = 2;
    } else {
        digits[0] = value;
    }

    const float cell_w = 0.64f;
    const float gap_w  = 0.06f;
    float total_u = (nd == 2) ? (cell_w * 2.0f + gap_w) : cell_w;

    /* 按画布尺寸居中缩放, 保证两位数字永不裁边 */
    float scale = (float)h;
    if (total_u * scale > (float)w) {
        scale = (float)w / total_u;
    }
    float ox = ((float)w - total_u * scale) * 0.5f;
    float oy = ((float)h - scale) * 0.5f;

    int fr, fgc, fb;
    int tr, tgc, tb;
    int br, bgc, bb;
    unpack(fg, &fr, &fgc, &fb);
    unpack(bg_top, &tr, &tgc, &tb);
    unpack(bg_bot, &br, &bgc, &bb);

    int denom = (h > 1) ? (h - 1) : 1;
    for (int j = 0; j < h; j++) {
        int row_r = tr + ((br - tr) * j) / denom;
        int row_g = tgc + ((bgc - tgc) * j) / denom;
        int row_b = tb + ((bb - tb) * j) / denom;
        for (int i = 0; i < w; i++) {
            int hit = 0;
            for (int sj = 0; sj < 2; sj++) {
                float py = (float)j + 0.25f + 0.5f * (float)sj;
                float v = (py - oy) / scale;
                for (int si = 0; si < 2; si++) {
                    float px = (float)i + 0.25f + 0.5f * (float)si;
                    float u = (px - ox) / scale;
                    bool on = false;
                    if (nd == 1) {
                        on = in_digit(digits[0], u, v);
                    } else {
                        if (u < cell_w) {
                            on = in_digit(digits[0], u, v);
                        } else if (u >= cell_w + gap_w) {
                            on = in_digit(digits[1], u - (cell_w + gap_w), v);
                        }
                    }
                    if (on) hit++;
                }
            }
            int r = (row_r * (4 - hit) + fr * hit) / 4;
            int g = (row_g * (4 - hit) + fgc * hit) / 4;
            int b = (row_b * (4 - hit) + fb * hit) / 4;
            buf[j * w + i] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

void ui_digits_draw(uint16_t *buf, int w, int h, int value, uint16_t fg, uint16_t bg)
{
    ui_digits_draw_grad(buf, w, h, value, fg, bg, bg);
}
