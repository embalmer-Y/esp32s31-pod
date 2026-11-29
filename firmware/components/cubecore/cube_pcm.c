/*
 * cube_pcm.c —— PCM 小工具(说明见 cube_pcm.h)
 */
#include "cube_pcm.h"

void cube_pcm_ramp_gain(int16_t *pcm, size_t frames, int32_t g_from, int32_t g_to)
{
    if (pcm == NULL || frames == 0) return;
    if (g_from < 0) g_from = 0;
    if (g_to < 0) g_to = 0;
    if (g_from >= 32767 && g_to >= 32767) return;
    if (g_from > 32767) g_from = 32767;
    if (g_to > 32767) g_to = 32767;
    /* 样本之间用定点步进(每段只做一次除法); Q32 累加, 精度足够。
     * (负数左移是未定义行为, 所以用乘 2^32) */
    int64_t acc = (int64_t)g_from * 4294967296LL;
    int64_t step = ((int64_t)g_to - g_from) * 4294967296LL / (int64_t)frames;
    int16_t *p = pcm;
    for (size_t i = 0; i < frames; i++, p += 2, acc += step) {
        int32_t g = (int32_t)(acc >> 32);
        if (g <= 0) {
            p[0] = 0;
            p[1] = 0;
        } else if (g < 32767) {
            p[0] = (int16_t)(((int32_t)p[0] * g) >> 15);
            p[1] = (int16_t)(((int32_t)p[1] * g) >> 15);
        }
    }
}
