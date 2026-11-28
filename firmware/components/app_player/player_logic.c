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
