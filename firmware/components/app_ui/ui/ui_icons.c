/*
 * ui_icons.c —— 播放器的小图标(纯像素; 说明见 ui_icons.h)
 */
#include <stdbool.h>
#include <stddef.h>

#include "ui_icons.h"

/* 图标内的归一化坐标(0..1): 点 (u, v) 在不在图形里 */
static bool in_rect(float u, float v, float x0, float y0, float x1, float y1)
{
    return u >= x0 && u < x1 && v >= y0 && v < y1;
}

static float tri_sign(float px, float py, float ax, float ay, float bx, float by)
{
    return (px - bx) * (ay - by) - (ax - bx) * (py - by);
}

static bool in_tri(float u, float v, float ax, float ay, float bx, float by, float cx, float cy)
{
    float d1 = tri_sign(u, v, ax, ay, bx, by);
    float d2 = tri_sign(u, v, bx, by, cx, cy);
    float d3 = tri_sign(u, v, cx, cy, ax, ay);
    bool neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    bool pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

static bool in_icon(ui_icon_t icon, float u, float v)
{
    switch (icon) {
    case UI_ICON_PLAY:
        return in_tri(u, v, 0.24f, 0.10f, 0.24f, 0.90f, 0.88f, 0.50f);
    case UI_ICON_PAUSE:
        return in_rect(u, v, 0.24f, 0.15f, 0.43f, 0.85f) || in_rect(u, v, 0.57f, 0.15f, 0.76f, 0.85f);
    case UI_ICON_NEXT:
        return in_tri(u, v, 0.12f, 0.22f, 0.12f, 0.78f, 0.58f, 0.50f) ||
               in_rect(u, v, 0.66f, 0.22f, 0.84f, 0.78f);
    case UI_ICON_BARS:
    default:
        return in_rect(u, v, 0.18f, 0.28f, 0.33f, 0.72f) ||     /* 左: 中高 */
               in_rect(u, v, 0.43f, 0.10f, 0.58f, 0.90f) ||     /* 中: 最高 */
               in_rect(u, v, 0.68f, 0.38f, 0.83f, 0.62f);       /* 右: 最矮 */
    }
}

static void unpack(uint16_t c, int *r, int *g, int *b)
{
    *r = (c >> 11) & 0x1F;
    *g = (c >> 5) & 0x3F;
    *b = c & 0x1F;
}

void ui_icon_draw(uint16_t *buf, int size, ui_icon_t icon, uint16_t fg, uint16_t bg)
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
