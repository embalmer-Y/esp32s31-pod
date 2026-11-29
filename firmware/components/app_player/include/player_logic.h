/*
 * player_logic.h —— 播放器的判定逻辑(纯 C, 宿主可测; test/ 有回归)
 *
 * 这里不做任何 I/O: 取到的地址能不能播、下一首 / 上一首是哪首、连着跳过到几次该停、
 * 失败后等多久、暂停 / 续播时从文件的哪个字节接着来、还剩多久、淡入淡出的增益、
 * MP3 帧有多长 / 一帧到齐了没有 / 这一首解完了没有(2026-11-29 架构重构批次 D 从 app_player.c 收进来)。
 * 发请求、连 CDN、解码、推混音器的代码在 app_player.c 与 player_stream.c / player_decode.c。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cube_pcm.h"            /* cube_ramp_t */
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

/* ---- 淡入淡出(推给混音器之前, 乘在写入的 PCM 上; 位置 = 输出帧号, 贴着音频走) ----
 * 两条斜坡都是 cubecore 的 cube_ramp_t, 相乘就是每一帧的总增益:
 *   in  —— 起播淡入: 从出声的第一帧起 fade_in 帧之内 0 → 1;
 *   out —— 歌的结尾淡出: 铺在 [结尾帧号 − len, 结尾帧号] 上, 1 → 下限。结尾帧号是估出来的, 每一圈都在更新,
 *          斜坡跟着挪; 增益只降不升(估得不准时停在原地等, 不会歌没放完就没声)。下限: 数据没收完、结尾
 *          还没确定时留一点点, 确定是最后一帧了再由调用方收尾。
 * "让声音停下来"(换歌 / 暂停 / 停止)的淡出不在这里 —— 那时音频已经在混音器里了, 由混音器按拍号做
 * (audio_mixer_source_fade_out), 用的也是 cube_ramp_t。 */
typedef struct {
    cube_ramp_t in;            /* len == 0 = 不淡入 */
    bool        out_on;
    int32_t     out_gain_q15;  /* 到现在为止淡出的增益(只降不升) */
    cube_ramp_t out;
} player_fade_t;

/* 每首歌出声时(新歌 / 续播 / 接上下一首)调一次: 从 now_frame 帧起 len_frames 帧之内从 0 升到 1 */
void player_fade_in(player_fade_t *f, uint64_t now_frame, uint64_t len_frames);
/* 歌的结尾淡出: 结尾大约在 song_end_frame 帧(0 = 没有估计 → 不淡出), 斜坡长 len_frames 帧, 降到 floor_q15。
 * 每一圈都用最新的估计调一次 */
void player_fade_out(player_fade_t *f, uint64_t song_end_frame, uint64_t len_frames, int32_t floor_q15);
/* 从第 frame0 帧起(共 frames 帧)这一段 PCM 的总增益: *g0 是这一帧起点的, *g1 是这一帧之后(下一帧起点)的;
 * 都是 32767 就是不衰减。调用方用 cube_pcm_ramp_gain(pcm, frames, g0, g1) 乘上去 —— 前后两帧首尾相接 */
void player_fade_gains(player_fade_t *f, uint64_t frame0, uint64_t frames, int32_t *g0, int32_t *g1);

/* 结尾帧号 = 现在解到第 dec_frame 帧 + 估计还剩 remain_ms 毫秒 × 每毫秒的帧数(remain_ms <= 0 = 没有估计, 回 0)。
 * 淡出的增益按帧在歌里的序号算, 不按写入的时刻 —— 一圈循环里可能一口气解几十帧(网络慢、混音器腾出了空间),
 * 它们各自的播出时刻不同, 增益必须各算各的 */
static inline uint64_t player_song_end_frame(uint64_t dec_frame, int64_t remain_ms, uint32_t rate_hz)
{
    if (remain_ms <= 0 || rate_hz < 1000) return 0;
    return dec_frame + (uint64_t)remain_ms * (rate_hz / 1000u);
}

/* 给 PCM 乘斜坡增益在 cubecore 的 cube_pcm_ramp_gain(cube_pcm.h; 混音器的"淡出后停掉"用的也是它) */

/* ---- MP3 帧的三个判定(解码循环每一步都要问) ----
 * MPEG Layer III 一帧多长(字节), 从帧头算; 和 minimp3 用的是同一个公式。0 = 不是合法的 Layer III 帧头 */
int player_mp3_frame_length(const uint8_t *h);

typedef enum {
    PLFR_GO = 0,     /* 交给解码器 */
    PLFR_WAIT,       /* 还没到齐: 等更多数据, 什么都别动 */
    PLFR_LAST,       /* 这一首到此为止: 把这一帧自己的帧头(4 字节)接在它后面凑数再交给解码器, 并按"最后一帧"处理 */
} player_frame_ready_t;

/* 解码前的缓冲里有 left 字节, 头上这一帧按帧头算长 flen(0 = 帧头不合法, 比如 ID3 标签); eof = 这一首网络收完了。
 * minimp3 的脾气(2026-11-28 读源码 + 板上实测): 交进去的这一帧后面必须跟着下一帧的帧头(4 个字节), 否则它认为
 * 失步, 把整个解码器状态清零重同步 —— 听感是持续的杂音。所以帧头合法时要等"整帧 + 下一帧帧头"都到齐;
 * 收完了还缺那 4 个字节, 就用这一帧自己的帧头凑数(它只看 4 个字节)。帧头不合法时照常交给它, 由它自己找下一帧 */
player_frame_ready_t player_frame_ready(int flen, int left, bool eof);

/* 这一首的数据是不是都解完了(解码循环每一步之后问): 网络收完了、环里属于这一首的不剩了, 并且
 * 解码前的缓冲也空了 —— 或者只剩半帧 / 垃圾(这一轮什么都没解出来)而混音器有地方, 再等也等不来东西 */
bool player_seg_done(bool eof, size_t in_ring, size_t pending_len, bool decoded_any, size_t pcm_free, size_t need_free);

#ifdef __cplusplus
}
#endif
