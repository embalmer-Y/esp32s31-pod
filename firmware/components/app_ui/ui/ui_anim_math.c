/*
 * ui_anim_math.c —— 单曲页播放动画的纯整数数学计算(纯 C, 不依赖 LVGL 与 libm; 说明见 ui_anim_math.h)
 */
#include <stddef.h>

#include "ui_anim_math.h"

/* 64 点归一化正弦查表: round((1 + sin(2*pi*i/64)) * 127.5), 范围 [0, 255] */
static const uint8_t SINE64[64] = {
    128, 140, 152, 165, 176, 188, 199, 209,
    218, 226, 234, 240, 246, 250, 253, 255,
    255, 255, 253, 250, 246, 240, 234, 226,
    218, 209, 199, 188, 176, 165, 152, 140,
    128, 115, 103,  90,  79,  67,  56,  46,
     37,  29,  21,  15,   9,   5,   2,   0,
      0,   0,   2,   5,   9,  15,  21,  29,
     37,  46,  56,  67,  79,  90, 103, 115,
};

/* 13 根音柱的对称声谱包络权重(%, 中间主条最高、两侧饱满展开) */
static const uint8_t BAR_ENV[UI_ANIM_BAR_COUNT] = {
    52, 62, 72, 82, 90, 96, 100, 96, 90, 82, 72, 62, 52,
};
/* 主频与谐波步进(每帧在 64 点表上前进的格数; 12fps 下周期约 1.8~3.2 秒, 柔和有层次) */
static const uint8_t BAR_FREQ1[UI_ANIM_BAR_COUNT] = {
     2,  3,  2,  3,  2,  3,   3,  3,  2,  3,  2,  3,  2,
};
static const uint8_t BAR_PHASE1[UI_ANIM_BAR_COUNT] = {
     0,  9, 19, 29, 39, 49,  58, 13, 23, 33, 43, 53,  5,
};
static const uint8_t BAR_FREQ2[UI_ANIM_BAR_COUNT] = {
     3,  4,  5,  4,  5,  4,   5,  4,  5,  4,  5,  4,  3,
};
static const uint8_t BAR_PHASE2[UI_ANIM_BAR_COUNT] = {
    17,  3, 31, 47, 11, 27,  41, 55,  7, 21, 37, 51, 13,
};

/* 静态保底高度(偶数对齐, 对称波峰) */
static const uint16_t BAR_STATIC[UI_ANIM_BAR_COUNT] = {
    56, 74, 96, 118, 142, 166, 184, 166, 142, 118, 96, 74, 56,
};

static uint16_t clamp_even_h(uint32_t h)
{
    if (h < UI_ANIM_BAR_MIN_H) h = UI_ANIM_BAR_MIN_H;
    if (h > UI_ANIM_BAR_MAX_H) h = UI_ANIM_BAR_MAX_H;
    h &= ~1u;
    if (h < UI_ANIM_BAR_MIN_H) h = UI_ANIM_BAR_MIN_H;
    return (uint16_t)h;
}

void ui_anim_bars_compute(uint32_t frame, bool playing, uint8_t audio_level,
                          uint16_t out_h[UI_ANIM_BAR_COUNT])
{
    if (out_h == NULL) return;
    if (!playing) {
        for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
            out_h[i] = UI_ANIM_BAR_MIN_H;
        }
        return;
    }

    uint32_t gain = 100u;
    if (audio_level > 0u) {
        uint32_t lv = (audio_level > 100u) ? 100u : (uint32_t)audio_level;
        gain = 30u + (lv * 70u) / 100u;     /* 30%..100% 调制 */
    }

    uint32_t span = (uint32_t)(UI_ANIM_BAR_MAX_H - UI_ANIM_BAR_MIN_H);
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        uint32_t p1 = (frame * BAR_FREQ1[i] + BAR_PHASE1[i]) & 63u;
        uint32_t p2 = (frame * BAR_FREQ2[i] + BAR_PHASE2[i]) & 63u;
        uint32_t wave = ((uint32_t)SINE64[p1] * 2u + (uint32_t)SINE64[p2]) / 3u;  /* 0..255 */
        /* 加 14% 底噪偏移避免所有条同时贴底 */
        uint32_t energy = 36u + (wave * 219u) / 255u;                             /* 36..255 */
        uint32_t add = (span * BAR_ENV[i] * energy * gain) / (100u * 255u * 100u);
        out_h[i] = clamp_even_h((uint32_t)UI_ANIM_BAR_MIN_H + add);
    }
}

uint16_t ui_anim_bars_static_h(int idx)
{
    if (idx < 0 || idx >= UI_ANIM_BAR_COUNT) return UI_ANIM_BAR_MIN_H;
    return BAR_STATIC[idx];
}

bool ui_anim_bars_approach(uint16_t cur_h[UI_ANIM_BAR_COUNT],
                           const uint16_t target_h[UI_ANIM_BAR_COUNT],
                           uint16_t max_step)
{
    if (cur_h == NULL || target_h == NULL) return false;
    if (max_step == 0u) max_step = 1u;
    bool moved = false;
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        if (cur_h[i] < target_h[i]) {
            uint16_t diff = (uint16_t)(target_h[i] - cur_h[i]);
            cur_h[i] = (diff <= max_step) ? target_h[i] : (uint16_t)(cur_h[i] + max_step);
            moved = true;
        } else if (cur_h[i] > target_h[i]) {
            uint16_t diff = (uint16_t)(cur_h[i] - target_h[i]);
            cur_h[i] = (diff <= max_step) ? target_h[i] : (uint16_t)(cur_h[i] - max_step);
            moved = true;
        }
    }
    return moved;
}
