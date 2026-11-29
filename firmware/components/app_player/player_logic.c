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

/* 两个 Q15 增益相乘。32767 在 Q15 里是 32767/32768 而不是 1, 两个"不衰减"直接乘会变成 32766 ——
 * 所以有一头不衰减就直接取另一头; 其余四舍五入 */
static inline int32_t mul_q15(int32_t a, int32_t b)
{
    if (a >= 32767) return b;
    if (b >= 32767) return a;
    return (int32_t)(((int64_t)a * b + 16384) >> 15);
}

void player_fade_in(player_fade_t *f, uint64_t now_frame, uint64_t len_frames)
{
    if (f == NULL) return;
    cube_ramp_set(&f->in, now_frame, len_frames, 0, 32767);
}

void player_fade_out(player_fade_t *f, uint64_t song_end_frame, uint64_t len_frames, int32_t floor_q15)
{
    if (f == NULL) return;
    if (song_end_frame == 0 || len_frames == 0 || song_end_frame < len_frames) {
        f->out_on = false;                    /* 没有估计 / 斜坡放不下: 不淡出 */
        return;
    }
    if (!f->out_on) f->out_gain_q15 = 32767;  /* 刚开始淡出: 从满增益起 */
    f->out_on = true;
    cube_ramp_set(&f->out, song_end_frame - len_frames, len_frames, 32767, (floor_q15 < 0) ? 0 : floor_q15);
}

void player_fade_gains(player_fade_t *f, uint64_t frame0, uint64_t frames, int32_t *g0, int32_t *g1)
{
    int32_t in0 = 32767, in1 = 32767, out0 = 32767, out1 = 32767;
    if (f != NULL) {
        in0 = cube_ramp_at(&f->in, frame0);
        in1 = cube_ramp_at(&f->in, frame0 + frames);
        if (f->out_on) {
            out0 = f->out_gain_q15;
            out1 = cube_ramp_at(&f->out, frame0 + frames);
            if (out1 > out0) out1 = out0;     /* 只降不升 */
            f->out_gain_q15 = out1;
        }
    }
    if (g0 != NULL) *g0 = mul_q15(in0, out0);
    if (g1 != NULL) *g1 = mul_q15(in1, out1);
}

/* ==================== MP3 帧的三个判定 ==================== */
int player_mp3_frame_length(const uint8_t *h)
{
    static const int br_v1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    static const int br_v2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
    static const int sr_v1[3][4] = { { 44100, 48000, 32000, 0 }, { 22050, 24000, 16000, 0 }, { 11025, 12000, 8000, 0 } };
    if (h == NULL || h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
    int ver = (h[1] >> 3) & 3;                  /* 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5, 1 = 保留 */
    if (ver == 1 || ((h[1] >> 1) & 3) != 1) return 0;       /* 只认 Layer III */
    int bi = h[2] >> 4, si = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
    if (bi == 0 || bi == 15 || si == 3) return 0;          /* 自由格式 / 非法码率 / 非法采样率: 交给解码器自己判断 */
    int br = (ver == 3) ? br_v1[bi] : br_v2[bi];
    int sr = sr_v1[ver == 3 ? 0 : (ver == 2 ? 1 : 2)][si];
    int samples = (ver == 3) ? 1152 : 576;
    return samples / 8 * br * 1000 / sr + pad;
}

player_frame_ready_t player_frame_ready(int flen, int left, bool eof)
{
    if (flen <= 0 || left >= flen + 4) return PLFR_GO;      /* 帧头不合法, 或者"整帧 + 下一帧帧头"都到齐了 */
    if (eof && left >= flen) return PLFR_LAST;              /* 收完了: 整帧在, 只缺下一帧的帧头 */
    return PLFR_WAIT;
}

bool player_seg_done(bool eof, size_t in_ring, size_t pending_len, bool decoded_any, size_t pcm_free, size_t need_free)
{
    if (!eof || in_ring != 0) return false;
    if (pending_len == 0) return true;                      /* 都解完了 */
    return !decoded_any && pcm_free >= need_free;           /* 尾巴上只剩半帧 / 垃圾: 丢掉 */
}
