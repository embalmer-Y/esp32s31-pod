/*
 * player_logic.h —— 播放器的判定逻辑(纯 C, 宿主可测; test/ 有回归)
 *
 * 这里不做任何 I/O: 取到的地址能不能播、下一首 / 上一首是哪首、连着跳过到几次该停、
 * 失败后等多久、暂停 / 续播时从文件的哪个字节接着来。发请求、连 CDN、解码、推混音器
 * 的代码在 app_player.c。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ncm_resp.h"            /* ncm_song_url_t */

#ifdef __cplusplus
extern "C" {
#endif

/* 取到的地址能不能播(DESIGN.md §5.4: 播不了的歌如实处理, 不绕过):
 * 问到了结论、有地址、是 MP3。没写格式的也算 —— 服务器对老接口不总给 type; 写了别的格式
 * (VIP 账号 br=999000 时给的是 FLAC)就不播。试听片段算能播(只有几十秒), 由调用方提示 */
bool player_url_usable(const ncm_song_url_t *u);

/* 一首歌播完、或按"下一首"之后的序号: 列表循环(末尾接开头)。没有歌(-1) */
int32_t player_next_index(int32_t cur, uint32_t count);

/* "上一首": 当前这首已经播了超过 PLAYER_RESTART_MS → 回到这首的开头(返回 cur);
 * 否则列表里的上一首(开头接末尾)。cur 无效时回 -1 */
int32_t player_prev_index(int32_t cur, uint32_t count, uint32_t position_ms);
#define PLAYER_RESTART_MS      3000

/* 连着跳过: 到上限就停下(整张歌单都播不了时不没完没了地发请求) */
#define PLAYER_MAX_SKIPS       10
bool player_skip_limit_reached(unsigned consecutive_skips);

/* 失败重试: 最多 PLAYER_MAX_RETRY 次, 第 attempt 次失败后等 player_retry_wait_ms(attempt)
 * 毫秒(1000 / 2000 / 4000) */
#define PLAYER_MAX_RETRY       3
uint32_t player_retry_wait_ms(unsigned attempt);

/* 地址该不该重新取: 有效期 expi_s 秒, 取到之后已经过了 age_s 秒; 留 PLAYER_URL_MARGIN_S 余量。
 * 服务器没给有效期(expi_s <= 0)时按 0 秒算 —— 只有要重新连 CDN 的时候才会问这个问题,
 * 那时重新取一次最稳妥 */
#define PLAYER_URL_MARGIN_S    60
bool player_url_stale(int32_t expi_s, uint32_t age_s);

/* ---- 续播定位点 ----
 * 每解出一帧记一笔"这一帧的输出从第几帧开始(48k), 它从文件的第几个字节开始"。
 * 暂停时记下已经播出去的帧数, 续播时找到"起点不超过它"的最后一帧(正是暂停那一刻在播的那帧),
 * 从它的字节位置重新连 CDN(DESIGN.md §5.4: 断线 / 暂停后按字节位置续播) */
typedef struct {
    uint64_t frames;        /* 这一帧的输出在累计输出里的起始帧号 */
    uint64_t byte_pos;      /* 这一帧在文件里的起始字节 */
} player_anchor_t;

typedef struct {
    player_anchor_t *a;
    size_t cap;
    size_t n;               /* 有效笔数(最多 cap) */
    size_t head;            /* 最新的一笔在 a[head] */
} player_anchors_t;

void player_anchors_reset(player_anchors_t *an);
void player_anchors_push(player_anchors_t *an, uint64_t frames, uint64_t byte_pos);
/* 找"起始帧号 <= want"的最新一帧(= 播到第 want 帧时正在播的那一帧)。没有 = false */
bool player_anchors_find(const player_anchors_t *an, uint64_t want_frames, player_anchor_t *out);
/* 同上, 只取字节位置; 没有 = 0 */
uint64_t player_anchors_byte_for(const player_anchors_t *an, uint64_t want_frames);

/* 已经播出去的帧数: 累计输出 cum_frames, 混音器里还压着 buffered_bytes 字节(立体声 16 位, 每帧 4 字节) */
static inline uint64_t player_played_frames(uint64_t cum_frames, size_t buffered_bytes)
{
    uint64_t buf = buffered_bytes / 4;
    return (cum_frames > buf) ? (cum_frames - buf) : 0;
}

/* Range 请求头: "bytes=<from>-"。放不下返回 false, out 不动 */
bool player_range_header(char *out, size_t cap, uint64_t from);

/* ==================== 还剩多久 / 预取下一首 / 结尾淡出(DESIGN.md §5.4, 2026-11-29) ====================
 * 当前歌还剩 lead 毫秒(用户定 5 秒)时, 开始取下一首的地址并下载; 听感上还剩 lead 毫秒时开始淡出。
 * "还剩多久"是估出来的, 下面三样都不做 I/O。 */

/* 估算还剩多久要的进度 */
typedef struct {
    uint64_t file_size;        /* 取地址响应里的文件大小; 0 = 服务器没给 */
    uint64_t first_frame;      /* 第一个解出来的帧在文件的第几个字节(标签之后); PLAYER_NO_POS = 还没有 */
    uint64_t dec_bytes;        /* 解码器现在在文件的第几个字节 */
    uint64_t out_frames;       /* 一共解出多少帧(采样率 rate_hz) */
    uint32_t duration_ms;      /* 歌曲详情里的时长; 0 = 不知道 */
} player_progress_t;

#define PLAYER_NO_POS           UINT64_MAX
#define PLAYER_EST_MIN_MS       2000    /* 至少解出这么久才按字节折算(样本太少, 帧级误差大) */

/* 解码位置离这首歌的结尾还有多少毫秒; < 0 = 算不出来(大小和时长都没有, 或者刚开始)。
 * 有文件大小: 剩下的字节 ÷(已解出的音频字节 ÷ 已解出的时间) —— 开头的标签不算音频字节。
 * 没有大小、有歌曲时长: 时长 − 已解出的时间 */
int64_t player_remaining_ms(const player_progress_t *p, uint32_t rate_hz);

/* 还剩 remain_ms, 是不是到了该动手的时候(0 ≤ remain_ms ≤ lead_ms) */
bool player_in_lead_window(int64_t remain_ms, uint32_t lead_ms);

/* 预取时发现 *target 这一首播不了: 往后找下一个该预取的序号(列表循环)。
 * 返回 false = 不用再找了 —— 连着跳过到上限 / 没有歌 / 绕一圈回到正在播的这首(歌单里只有它) */
bool player_prefetch_next(int32_t *target, int32_t cur, uint32_t count, unsigned consecutive_skips);

/* ---- 结尾淡出 ----
 * 增益随"这一帧播出的时候歌还剩多久"走: 还剩 lead_ms 时是 1, 放完时是 0, 中间线性。只降不升 —— 剩余时间
 * 估得不准时增益停在原地等, 不会歌没放完就没声; floor_q15 是下限(数据没收完、结尾还没确定时留一点点,
 * 确定是最后一帧了再由调用方收尾)。增益是 Q15(32767 = 不衰减)。什么时候开始: 解码位置的剩余时间进了
 * player_in_lead_window(那时写下去的帧播出时正好还剩 lead_ms) */
typedef struct {
    bool    on;
    int32_t gain_q15;          /* 到现在这一帧末尾为止的增益 */
} player_fade_out_t;

void player_fade_out_begin(player_fade_out_t *f);

/* 淡出的增益按"这一帧在歌里的序号"算, 不按写入的时刻 —— 一圈循环里可能一口气解几十帧(网络慢、混音器
 * 腾出了空间), 它们各自的播出时刻不同, 增益必须各算各的:
 *   结尾帧号 = 现在解到第 dec_frame 帧 + 估计还剩 remain_ms 毫秒 × 每毫秒的帧数(remain_ms <= 0 = 没有估计, 回 0);
 *   第 frame 帧播出时还剩多久 = (结尾帧号 − frame) 换算成毫秒(过了结尾 = 0)。 */
static inline uint64_t player_song_end_frame(uint64_t dec_frame, int64_t remain_ms, uint32_t rate_hz)
{
    if (remain_ms <= 0 || rate_hz < 1000) return 0;
    return dec_frame + (uint64_t)remain_ms * (rate_hz / 1000u);
}
static inline int64_t player_frame_remain_ms(uint64_t song_end_frame, uint64_t frame, uint32_t rate_hz)
{
    if (song_end_frame == 0 || rate_hz == 0 || frame >= song_end_frame) return 0;
    return (int64_t)((song_end_frame - frame) * 1000u / rate_hz);
}
/* 推进到"播出时还剩 remain_ms"的那一帧, 返回这一帧之后该到的增益(没开始时一直是 32767) */
int32_t player_fade_out_step(player_fade_out_t *f, int64_t remain_ms, uint32_t lead_ms, int32_t floor_q15);

/* ---- 起播淡入 ----
 * 从第 start_frame 帧起, len_frames 帧之内从 0 升到 1(采样率同输出的 48k, 按输出帧号算) */
typedef struct {
    bool     on;
    uint64_t start_frame;
    uint64_t len_frames;
} player_fade_in_t;

void player_fade_in_begin(player_fade_in_t *f, uint64_t now_frame, uint64_t len_frames);
/* 第 frame 帧的增益(Q15); 没开 = 32767 */
int32_t player_fade_in_gain(const player_fade_in_t *f, uint64_t frame);

/* 把一段 PCM(立体声交错, frames 帧)的增益从 g_from 线性变到 g_to(Q15): 第 0 帧是 g_from, 这一帧之后
 * (下一帧的开头)才是 g_to, 所以前后两帧首尾相接、没有台阶。两头都不衰减就一个样本不动 */
void player_apply_gain(int16_t *pcm, size_t frames, int32_t g_from_q15, int32_t g_to_q15);

#ifdef __cplusplus
}
#endif
