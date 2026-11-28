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

#ifdef __cplusplus
}
#endif
