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
    switch (icon) {
    case UI_ICON_PLAY:
        return in_tri(u, v, 0.24f, 0.10f, 0.24f, 0.90f, 0.88f, 0.50f);
    case UI_ICON_PAUSE:
        return in_rect(u, v, 0.24f, 0.15f, 0.43f, 0.85f) || in_rect(u, v, 0.57f, 0.15f, 0.76f, 0.85f);
    case UI_ICON_NEXT:
        return in_tri(u, v, 0.12f, 0.22f, 0.12f, 0.78f, 0.58f, 0.50f) ||
               in_rect(u, v, 0.66f, 0.22f, 0.84f, 0.78f);
    case UI_ICON_PREV:
        return in_rect(u, v, 0.16f, 0.22f, 0.34f, 0.78f) ||
               in_tri(u, v, 0.88f, 0.22f, 0.88f, 0.78f, 0.42f, 0.50f);
    case UI_ICON_HEART:
        /* 双上半圆 + 中间桥接 + 下三角拼合的极简实心心形 */
        return in_circle(u, v, 0.32f, 0.34f, 0.20f) ||
               in_circle(u, v, 0.68f, 0.34f, 0.20f) ||
               in_rect(u, v, 0.32f, 0.34f, 0.68f, 0.46f) ||
               in_tri(u, v, 0.145f, 0.44f, 0.855f, 0.44f, 0.50f, 0.86f);
    case UI_ICON_CALENDAR: {
        /* 圆角方框轮廓(线宽 ~0.09) + 顶双短耳 + 中心圆点 */
        bool frame = in_rrect(u, v, 0.14f, 0.24f, 0.86f, 0.86f, 0.12f) &&
                     !in_rrect(u, v, 0.23f, 0.33f, 0.77f, 0.77f, 0.05f);
        bool ears  = in_rect(u, v, 0.28f, 0.12f, 0.37f, 0.29f) ||
                     in_rect(u, v, 0.63f, 0.12f, 0.72f, 0.29f);
        bool dot   = in_circle(u, v, 0.50f, 0.56f, 0.095f);
        return frame || ears || dot;
    }
    case UI_ICON_TREND:
        /* 三根递增细圆角竖条(左矮 / 中中 / 右高) */
        return in_rrect(u, v, 0.16f, 0.54f, 0.29f, 0.84f, 0.05f) ||
               in_rrect(u, v, 0.435f, 0.36f, 0.565f, 0.84f, 0.05f) ||
               in_rrect(u, v, 0.71f, 0.18f, 0.84f, 0.84f, 0.05f);
    case UI_ICON_CHEVRON_R:
        /* 两段 45° 细斜线组成的极简右折箭头 › */
        return in_capsule(u, v, 0.36f, 0.22f, 0.64f, 0.50f, 0.055f) ||
               in_capsule(u, v, 0.64f, 0.50f, 0.36f, 0.78f, 0.055f);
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
