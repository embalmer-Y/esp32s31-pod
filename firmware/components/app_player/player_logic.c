/*
 * player_logic.c —— 播放器的判定逻辑(纯 C; 说明见 player_logic.h)
 */
#include "player_logic.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

bool player_url_usable(const ncm_song_url_t *u)
{
    if (u == NULL || !u->ok || u->url[0] == 0) return false;
    return (u->type[0] == 0) || (strcmp(u->type, "mp3") == 0);
}

int32_t player_next_index(int32_t cur, uint32_t count)
{
    if (count == 0) return -1;
    if (cur < 0 || (uint32_t)cur >= count) return 0;
    return ((uint32_t)cur + 1 == count) ? 0 : cur + 1;
}

int32_t player_prev_index(int32_t cur, uint32_t count, uint32_t position_ms)
{
    if (count == 0) return -1;
    if (cur < 0 || (uint32_t)cur >= count) return (int32_t)count - 1;
    if (position_ms > PLAYER_RESTART_MS) return cur;     /* 回到这首的开头 */
    return (cur == 0) ? (int32_t)count - 1 : cur - 1;
}

bool player_skip_limit_reached(unsigned consecutive_skips)
{
    return consecutive_skips >= PLAYER_MAX_SKIPS;
}

uint32_t player_retry_wait_ms(unsigned attempt)
{
    uint32_t ms = 1000;
    for (unsigned i = 1; i < attempt && ms < 60000u; i++) ms *= 2;
    return ms;
}

bool player_url_stale(int32_t expi_s, uint32_t age_s)
{
    int32_t life = (expi_s > 0) ? expi_s : 0;
    if (life <= PLAYER_URL_MARGIN_S) return true;
    return age_s > (uint32_t)(life - PLAYER_URL_MARGIN_S);
}

void player_anchors_reset(player_anchors_t *an)
{
    if (an == NULL) return;
    an->n = 0;
    an->head = 0;
}

void player_anchors_push(player_anchors_t *an, uint64_t frames, uint64_t byte_pos)
{
    if (an == NULL || an->a == NULL || an->cap == 0) return;
    an->head = (an->n == 0) ? 0 : (an->head + 1) % an->cap;
    an->a[an->head].frames = frames;
    an->a[an->head].byte_pos = byte_pos;
    if (an->n < an->cap) an->n++;
}

bool player_anchors_find(const player_anchors_t *an, uint64_t want_frames, player_anchor_t *out)
{
    if (an == NULL || an->a == NULL || an->n == 0) return false;
    /* 从最新的一笔往回找: 第一笔"起始帧号 <= want"的就是要的那一帧 */
    for (size_t k = 0; k < an->n; k++) {
        size_t i = (an->head + an->cap - k) % an->cap;
        if (an->a[i].frames <= want_frames) {
            if (out != NULL) *out = an->a[i];
            return true;
        }
    }
    return false;
}

uint64_t player_anchors_byte_for(const player_anchors_t *an, uint64_t want_frames)
{
    player_anchor_t a;
    return player_anchors_find(an, want_frames, &a) ? a.byte_pos : 0;
}

bool player_range_header(char *out, size_t cap, uint64_t from)
{
    if (out == NULL || cap == 0) return false;
    int need = snprintf(NULL, 0, "bytes=%" PRIu64 "-", from);   /* 先量, 放不下就不动 out */
    if (need < 0 || (size_t)need >= cap) return false;
    snprintf(out, cap, "bytes=%" PRIu64 "-", from);
    return true;
}

/* ==================== 还剩多久 / 预取下一首 / 结尾淡出 ==================== */

int64_t player_remaining_ms(const player_progress_t *p, uint32_t rate_hz)
{
    if (p == NULL || rate_hz == 0) return -1;
    uint64_t out_ms = p->out_frames * 1000u / rate_hz;
    if (p->file_size > 0 && p->first_frame != PLAYER_NO_POS && p->dec_bytes >= p->first_frame &&
        out_ms >= PLAYER_EST_MIN_MS) {
        uint64_t audio_bytes = p->dec_bytes - p->first_frame;    /* 到这里为止解过的音频字节(标签不算) */
        uint64_t left_bytes = (p->dec_bytes < p->file_size) ? p->file_size - p->dec_bytes : 0;
        return (int64_t)(left_bytes * out_ms / audio_bytes);
    }
    if (p->duration_ms > 0 && p->out_frames > 0) {
        int64_t r = (int64_t)p->duration_ms - (int64_t)out_ms;
        return (r < 0) ? 0 : r;
    }
    return -1;
}

bool player_in_lead_window(int64_t remain_ms, uint32_t lead_ms)
{
    return remain_ms >= 0 && remain_ms <= (int64_t)lead_ms;
}

bool player_prefetch_next(int32_t *target, int32_t cur, uint32_t count, unsigned consecutive_skips)
{
    if (target == NULL || player_skip_limit_reached(consecutive_skips)) return false;
    int32_t n = player_next_index(*target, count);
    if (n < 0 || n == cur) return false;
    *target = n;
    return true;
}

void player_fade_out_begin(player_fade_out_t *f)
{
    if (f == NULL) return;
    f->on = true;
    f->gain_q15 = 32767;
}

int32_t player_fade_out_step(player_fade_out_t *f, int64_t remain_ms, uint32_t lead_ms, int32_t floor_q15)
{
    if (f == NULL || !f->on) return 32767;
    int32_t target;
    if (remain_ms <= 0) {
        target = 0;
    } else if (remain_ms >= (int64_t)lead_ms || lead_ms == 0) {
        target = 32767;
    } else {
        target = (int32_t)(((uint64_t)remain_ms * 32767u + lead_ms / 2) / lead_ms);   /* 四舍五入 */
    }
    if (target < floor_q15) target = (floor_q15 < 0) ? 0 : floor_q15;                 /* 下限 */
    if (target > f->gain_q15) target = f->gain_q15;     /* 只降不升 */
    f->gain_q15 = target;
    return target;
}

void player_fade_in_begin(player_fade_in_t *f, uint64_t now_frame, uint64_t len_frames)
{
    if (f == NULL) return;
    f->on = len_frames > 0;
    f->start_frame = now_frame;
    f->len_frames = len_frames;
}

int32_t player_fade_in_gain(const player_fade_in_t *f, uint64_t frame)
{
    if (f == NULL || !f->on || f->len_frames == 0) return 32767;
    if (frame <= f->start_frame) return 0;
    uint64_t e = frame - f->start_frame;
    if (e >= f->len_frames) return 32767;
    return (int32_t)(e * 32767u / f->len_frames);
}

void player_apply_gain(int16_t *pcm, size_t frames, int32_t g_from, int32_t g_to)
{
    if (pcm == NULL || frames == 0) return;
    if (g_from < 0) g_from = 0;
    if (g_to < 0) g_to = 0;
    if (g_from >= 32767 && g_to >= 32767) return;
    if (g_from > 32767) g_from = 32767;
    if (g_to > 32767) g_to = 32767;
    /* 样本之间用定点步进(每帧只做一次除法); Q32 累加, 精度足够。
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
