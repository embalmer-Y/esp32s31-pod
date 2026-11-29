/*
 * cube_pcm.h —— PCM 小工具: 增益斜坡(纯 C, 宿主可测)
 *
 * 全机的淡入淡出只有这一种做法 —— 一条按"位置"走的线性斜坡(cube_ramp_t) + 把它乘到 PCM 上
 * (cube_pcm_ramp_gain):
 *   - 位置是帧号: 贴着音频走, 在推给混音器之前做 —— 播放器的起播淡入、歌的结尾淡出;
 *   - 位置是拍号: 贴着时间走, 在混音器的实时路径上做 —— 让已经在响的声音淡出后停掉(换歌 / 暂停 / 停止),
 *     用 cube_fade_t 封着"报位置、给这一拍的增益、走到尽头了"这三件事。
 * 斜坡之内每一帧(每一拍)的增益首尾相接(帧内 / 拍内也是斜坡), 没有台阶; 两头都不衰减时一个样本都不碰, 位精确。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把一段 PCM(立体声交错, frames 帧)的增益从 g_from 线性变到 g_to(Q15: 32767 = 不衰减): 第 0 帧是 g_from,
 * 这一帧之后(下一帧的开头)才是 g_to —— 前后两帧首尾相接, 没有台阶。负的当 0, 超过 32767 的当 32767;
 * 两头都不衰减就一个样本不动。不用栈上的大数组, 实时任务里也能调 */
void cube_pcm_ramp_gain(int16_t *pcm, size_t frames, int32_t g_from_q15, int32_t g_to_q15);

/* 一条按位置走的线性斜坡: 位置 <= start 时增益是 from; 位置 >= start + len 时是 to; 中间线性。
 * len == 0 表示这条斜坡不存在: 任何位置都不衰减(所以全零的结构体是安全的) */
typedef struct {
    uint64_t start;
    uint64_t len;
    int32_t  from_q15;
    int32_t  to_q15;
} cube_ramp_t;

void cube_ramp_set(cube_ramp_t *r, uint64_t start, uint64_t len, int32_t from_q15, int32_t to_q15);

/* 位置 pos 处的增益(Q15)。r 可空(当作不衰减) */
int32_t cube_ramp_at(const cube_ramp_t *r, uint64_t pos);

/* 按位置走的淡出控制: 从 start 起len 个位置之内 1 → 0, 走到尽头就结束。位置是绝对的(拍号 / 帧号),
 * 语义只封在这里 —— 调用方只管把"现在的位置"报进来(2026-11-29 板上抓到过一次: 调用方把相对位置报了进来,
 * 斜坡永远停在"起点之前 = 满增益", 听起来是硬切) */
typedef struct {
    cube_ramp_t ramp;         /* len == 0 = 没在淡出 */
} cube_fade_t;

/* 从 now_pos 起淡出 len 个位置(len < 1 按 1 算) */
static inline void cube_fade_start(cube_fade_t *f, uint64_t now_pos, uint64_t len)
{
    cube_ramp_set(&f->ramp, now_pos, (len < 1) ? 1 : len, 32767, 0);
}
static inline bool cube_fade_active(const cube_fade_t *f)
{
    return f != NULL && f->ramp.len != 0;
}
static inline void cube_fade_cancel(cube_fade_t *f)
{
    cube_ramp_set(&f->ramp, 0, 0, 32767, 32767);
}
/* 现在走到了 now_pos: *g0 / *g1 是这一拍起点 / 终点(下一拍的起点)的增益, 调用方用 cube_pcm_ramp_gain 乘上去。
 * 返回 true = 淡出还没完; false = 这是最后一拍(增益到 0 了), 输出完这一拍就该停。没在淡出时增益是满的、返回 true */
static inline bool cube_fade_beat(cube_fade_t *f, uint64_t now_pos, int32_t *g0, int32_t *g1)
{
    if (!cube_fade_active(f)) {
        if (g0 != NULL) *g0 = 32767;
        if (g1 != NULL) *g1 = 32767;
        return true;
    }
    if (g0 != NULL) *g0 = cube_ramp_at(&f->ramp, now_pos);
    if (g1 != NULL) *g1 = cube_ramp_at(&f->ramp, now_pos + 1);
    return (now_pos + 1) < (f->ramp.start + f->ramp.len);
}

#ifdef __cplusplus
}
#endif
