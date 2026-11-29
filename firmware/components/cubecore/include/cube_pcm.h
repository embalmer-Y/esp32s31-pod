/*
 * cube_pcm.h —— PCM 小工具(纯 C, 宿主可测)
 *
 * 增益斜坡: 播放器的结尾淡出 / 起播淡入(在推给混音器之前做)和混音器的"淡出后停掉"(手动切歌时对
 * 正在出声的音源做, 在实时路径上)用的是同一段代码 —— 两头都不衰减时一个样本都不碰, 位精确。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把一段 PCM(立体声交错, frames 帧)的增益从 g_from 线性变到 g_to(Q15: 32767 = 不衰减): 第 0 帧是 g_from,
 * 这一帧之后(下一帧的开头)才是 g_to —— 前后两帧首尾相接, 没有台阶。负的当 0, 超过 32767 的当 32767;
 * 两头都不衰减就一个样本不动。不用栈上的大数组, 实时任务里也能调 */
void cube_pcm_ramp_gain(int16_t *pcm, size_t frames, int32_t g_from_q15, int32_t g_to_q15);

/* 分 total 拍走完的一条斜坡上, 第 step 拍(从 total 数到 1)起点 / 终点的增益(Q15): 起点是 step/total,
 * 终点是 (step-1)/total —— 所以第 total 拍从 1 开始, 第 1 拍到 0 结束 */
static inline int32_t cube_ramp_step_q15(int step, int total)
{
    if (total <= 0 || step <= 0) return 0;
    if (step >= total) return 32767;
    return (int32_t)((int64_t)step * 32767 / total);
}

#ifdef __cplusplus
}
#endif
