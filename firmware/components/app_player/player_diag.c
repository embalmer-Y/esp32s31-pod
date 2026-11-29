/*
 * player_diag.c —— 播放器的诊断统计与排障开关(2026-11-29 架构重构批次 D 从 app_player.c 拆出;
 * 分工与共享的状态见 player_internal.h)
 *
 * 两类东西:
 *   - 采集点(player_diag_note_*): 播放器任务在解码 / 读网络的路上顺手记一笔 —— 帧数、耗时、读取长短、
 *     解不出来的帧的现场。原来这些 `s_st.xxx++` 散在解码和读网络的代码里, 现在收成几个调用;
 *   - 读取( app_player_diag / app_player_bad_events / app_player_grab_* )和排障开关( app_player_debug ):
 *     控制台任务调。
 * 采集在播放器任务、读取在控制台任务, 之间没有锁: 读到的是"写了一半"的统计, 对排障来说无所谓
 * (原来就是这样; 结构体里那几组数字不参与任何控制流程)。
 *
 * 排障抓取(2026-11-29 改): 原来第一次播放就分配 96KB、常驻, 每一首的开头都留一份。现在控制台打开过
 * `play grab on` 之后才分配, 之后每一首开始下载时留一份 —— 不用这个排障命令就不占这 96KB。
 */
#include "player_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "player";

static volatile bool s_grab_on;     /* 控制台打开过抓取: 下一首开始下载时分配并留一份 */

/* ==================== 采集点(播放器任务里调) ==================== */

void player_diag_note_decode(int64_t t0)
{
    s_st.dec_us += (uint32_t)(esp_timer_get_time() - t0);
    s_st.dec_n++;
}

void player_diag_note_rs(int64_t t0)
{
    s_st.rs_us += (uint32_t)(esp_timer_get_time() - t0);
}

void player_diag_note_read(int64_t t0)
{
    int64_t now = now_us();
    s_st.read_us += (uint32_t)(now - t0);
    s_st.reads++;
    uint32_t ms = (uint32_t)((now - t0) / 1000);
    if (ms > s_st.read_ms_max) s_st.read_ms_max = ms;
}

void player_diag_note_rx(int n, uint32_t rx)
{
    if (s_st.read_min == 0 || (uint32_t)n < s_st.read_min) s_st.read_min = (uint32_t)n;
    if ((uint32_t)n > s_st.read_max) s_st.read_max = (uint32_t)n;
    if (!s_grab_on || rx > APP_PLAYER_GRAB_BYTES) return;
    if (cube_psram_static((void **)&s_st.grab, APP_PLAYER_GRAB_BYTES) == NULL) return;
    /* 排障: 每一首开始下载时, 开头留一份 */
    size_t at = rx - (uint32_t)n;
    size_t take = APP_PLAYER_GRAB_BYTES - at;
    if ((size_t)n < take) take = (size_t)n;
    if (at == 0) s_st.grab_len = 0;
    memcpy(s_st.grab + at, s_st.chunk, take);
    s_st.grab_len = at + take;
}

/* 这一帧解不出来: 计数、位置, 以及前几处的现场(帧头、下一帧帧头、解码器比特池的前后、缓冲里有多少) */
void player_diag_note_bad(uint64_t pos_before, const uint8_t *start_p, int left_orig, size_t used, int rc,
                          int reserv_before)
{
    s_st.bad_frames++;
    if (s_st.bad_pos_n < sizeof(s_st.bad_pos) / sizeof(s_st.bad_pos[0])) {
        s_st.bad_pos[s_st.bad_pos_n++] = pos_before;
    }
    if (s_st.ev_n >= APP_PLAYER_BAD_EVT_MAX) return;
    app_player_bad_evt_t *e = &s_st.ev[s_st.ev_n++];
    memset(e, 0, sizeof(*e));
    int fb = MP3DebugLastFrameBytes(s_st.dec);
    e->pos = pos_before;
    e->file_pos = s_cur.rx - (uint32_t)s_st.pending_len - (uint32_t)cur_in_ring();
    e->rc = rc;
    e->consumed = (uint32_t)used;
    e->frame_bytes = fb;
    e->reserv_before = reserv_before;
    e->reserv_after = MP3DebugReserv(s_st.dec);
    e->pending_len = (uint32_t)left_orig;
    e->ring_used = (uint32_t)cube_ringbuf_available(s_st.ring);
    if (left_orig >= 4) memcpy(e->hdr, start_p, 4);
    if (fb > 0 && fb + 4 <= left_orig) memcpy(e->next, start_p + fb, 4);
}

/* 每 2 秒一行: 缓冲水位(网络环 / pending / 混音器里的 PCM)、读取情况、各阶段耗时、预取与淡出 */
void player_diag_log_buf(int64_t *last_log)
{
    int64_t now = now_us();
    if (*last_log == 0) *last_log = now;
    if (now - *last_log < 2000000) return;
    *last_log = now;
    ESP_LOGI(TAG, "buf: 环 %u KB(当前首 %u / 下一首 %u), pending %u B, 混音器 %u ms | 收 %u KB / %u 次读取(一次 %u~%u B, 最久 %u ms) | 认不出 %lu",
             (unsigned)(cube_ringbuf_available(s_st.ring) / 1024), (unsigned)(cur_in_ring() / 1024),
             (unsigned)((cube_ringbuf_available(s_st.ring) - cur_in_ring()) / 1024),
             (unsigned)s_st.pending_len,
             (unsigned)(audio_mixer_source_buffered(s_src) / 192), (unsigned)(s_cur.rx / 1024),
             (unsigned)s_st.reads, (unsigned)s_st.read_min, (unsigned)s_st.read_max,
             (unsigned)s_st.read_ms_max, (unsigned long)s_st.bad_frames);
    ESP_LOGI(TAG, "time: 开始后 %u ms: 读网络 %u ms, 解码 %u 帧 %u ms(每帧 %u us), 重采样+写 %u ms | 预取 %s, 增益 %d",
             (unsigned)((now - s_st.t_start) / 1000), (unsigned)(s_st.read_us / 1000),
             (unsigned)s_st.dec_n, (unsigned)s_st.dec_us / 1000,
             (unsigned)(s_st.dec_n != 0 ? s_st.dec_us / s_st.dec_n : 0),
             (unsigned)(s_st.rs_us / 1000), pf_word(s_pf.state), (int)s_fade.out_gain_q15);
}

/* 调试: 每一首在结尾淡出开始时自动录 10 秒混音器的输出(用 `rec get` 取), 每首只录一次。
 * reference_mode: 不预取的模式下没有淡出可录, 还剩 PL_REC_LEAD_MS 时录, 拿来当"没淡出"的参考 */
void player_diag_auto_rec(bool reference_mode, int64_t rem_ms)
{
    if (!s_debug_rec || s_rec_done) return;
    if (reference_mode) {
        if (!player_in_lead_window(rem_ms, PL_REC_LEAD_MS)) return;
        s_rec_done = true;
        ESP_LOGI(TAG, "fade: 不预取的模式, 还剩 %" PRId64 " ms: 自动录音(参考)", rem_ms);
        (void)audio_mixer_debug_record(10);
        return;
    }
    s_rec_done = true;
    esp_err_t err = audio_mixer_debug_record(10);
    ESP_LOGI(TAG, "fade: 自动录音 %s", esp_err_to_name(err));
}

/* ==================== 读取与排障开关(控制台任务调) ==================== */

void app_player_debug(int cmd, int32_t arg)
{
    switch (cmd) {
    case APP_PLAYER_DEBUG_DROP:
        s_debug_drop = true;
        break;
    case APP_PLAYER_DEBUG_NO_PREDICT:
        s_debug_nopredict = (arg != 0);
        break;
    case APP_PLAYER_DEBUG_FADE_REC:
        s_debug_rec = (arg != 0);
        break;
    case APP_PLAYER_DEBUG_GRAB:
        s_grab_on = (arg != 0);
        if (!s_grab_on) s_st.grab_len = 0;
        break;
    default:
        break;
    }
}

const uint8_t *app_player_grab_data(void)
{
    return s_st.grab_len != 0 ? s_st.grab : NULL;
}

size_t app_player_grab_len(void)
{
    return s_st.grab_len;
}

int app_player_bad_events(app_player_bad_evt_t *out, int max)
{
    int n = s_st.ev_n < max ? s_st.ev_n : max;
    for (int i = 0; i < n; i++) memcpy(&out[i], &s_st.ev[i], sizeof(out[i]));
    return n;
}

void app_player_diag(app_player_diag_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    {
        uint32_t u = audio_mixer_source_underruns(s_src);
        out->underruns = (u > s_drain_underruns) ? u - s_drain_underruns : 0;   /* 扣掉每首歌收尾的那一次 */
    }
    out->bad_frames = s_st.bad_frames;
    out->bad_pos_n = s_st.bad_pos_n;
    memcpy(out->bad_pos, s_st.bad_pos, sizeof(out->bad_pos));
    out->rx_bytes = s_cur.rx;
    out->dec_bytes = s_st.dec_bytes;
    out->rate_hz = s_st.rate_hz;
    out->resampled = (s_st.rate_hz != 0 && s_st.rs_rate != 0 && s_st.rs_rate != PL_RATE);
    out->mixer_ms = (uint32_t)(audio_mixer_source_buffered(s_src) / 192);
    out->ring_bytes = (s_st.ring != NULL) ? (uint32_t)cube_ringbuf_available(s_st.ring) : 0;   /* 首次播放前环还没分配 */
    out->reads = s_st.reads;
    out->read_min = s_st.read_min;
    out->read_max = s_st.read_max;
    /* 预取与淡出(2026-11-29) */
    out->rem_ms = (int32_t)s_st.rem_dec_ms;
    out->fade_q15 = s_fade.out_on ? s_fade.out_gain_q15 : 32767;
    out->file_size = s_cur.url.size;
    out->pf_state = (uint8_t)s_pf.state;
    out->pf_index = s_pf.touched ? s_pf.seg.index : -1;
    out->pf_rx = s_pf.seg.rx;
    out->ring_cur_bytes = (uint32_t)cur_in_ring();
}
