/*
 * player_stream.c —— 播放器的网络这一边(2026-11-29 架构重构批次 D 从 app_player.c 拆出;
 * 分工与共享的状态见 player_internal.h): 环形缓冲与"每首歌一段"、连 CDN、读数据进环、
 * 请 ncm 任务取地址并等结果、预取下一首的状态机。全部只在播放器任务里跑。
 *
 * 环形缓冲里的位置按"累计写入的第几个字节"记: 每首歌是一段, 读的时候不越过当前这一段的段尾,
 * 所以环里同时放着"当前歌的尾巴 + 下一首的开头"也不会串。
 * 日志不打播放地址(地址带签名参数)。
 */
#include "player_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "player";

/* ==================== 缓冲 ==================== */

/* 全部就绪才返回 true(第一次播放时分配, 之后常驻)。排障抓取用的那 96KB 不在这里: 只有打开过 `play grab on` 之后、下一首开始下载时才分配(player_diag_note_rx) —— 2026-11-29 之前它一播放就常驻 */
bool bufs_ready(void)
{
    if (s_st.ring == NULL) {
        s_st.ring = cube_ringbuf_create(PL_NET_RING_BYTES);
        if (s_st.ring == NULL) {
            ESP_LOGE(TAG, "no PSRAM block of %u bytes for the ring", (unsigned)PL_NET_RING_BYTES);
            return false;
        }
        ESP_LOGI(TAG, "ring: %u bytes in PSRAM (psram free now %u)", (unsigned)PL_NET_RING_BYTES,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    return cube_psram_static((void **)&s_st.anchors, sizeof(player_anchor_t) * PL_ANCHORS_N) != NULL &&
           cube_psram_static((void **)&s_st.chunk, PL_HTTP_CHUNK) != NULL &&
           cube_psram_static((void **)&s_st.pending, PL_PENDING_BYTES) != NULL &&
           cube_psram_static((void **)&s_st.pcm, 1152 * 2 * sizeof(int16_t)) != NULL &&
           cube_psram_static((void **)&s_st.rs_out, PL_RS_OUT_FRAMES * 2 * sizeof(int16_t)) != NULL;
}

/* 累计写入 = 累计读出 + 环里现存的 */
uint64_t wr_abs(void)
{
    return s_st.rd_abs + (uint64_t)cube_ringbuf_available(s_st.ring);
}

/* 正在播的这一首在环里还没读出来的字节(环里可能还有预取的下一首, 不算) */
size_t cur_in_ring(void)
{
    uint64_t end = s_cur.start_abs + s_cur.rx;
    return (end > s_st.rd_abs) ? (size_t)(end - s_st.rd_abs) : 0;
}

/* 换一首歌: 解码器、重采样器、定位点、统计、淡出全部归零(环和淡入的帧号不动) */
void song_state_reset(void)
{
    if (s_st.dec != NULL) MP3FreeDecoder(s_st.dec);
    s_st.dec = MP3InitDecoder();
    s_st.pending_len = 0;
    s_st.rs_rate = 0;
    player_anchors_reset(&s_st.an);
    s_st.dec_bytes = 0;
    s_st.reads = 0;
    s_st.read_min = 0;
    s_st.read_max = 0;
    s_st.read_ms_max = 0;
    s_st.dec_us = s_st.dec_n = s_st.read_us = s_st.rs_us = 0;
    s_st.t_start = 0;
    s_st.prebuf = true;
    s_st.t_first_byte = 0;
    s_st.underruns_seen = audio_mixer_source_underruns(s_src);   /* 只看这一首里新增的 */
    s_st.t_underrun = 0;
    s_st.grab_len = 0;
    s_st.bad_frames = 0;
    s_st.ev_n = 0;
    s_st.bad_pos_n = 0;
    s_st.rate_hz = 0;
    s_st.first_frame = PLAYER_NO_POS;
    s_st.rem_dec_ms = -1;
    s_st.song_end_frame = 0;
    s_st.playing_sent = false;
    s_rec_done = false;
    s_fade.out_on = false;                   /* 结尾淡出每首歌重新来 */
    s_fade.out_gain_q15 = 32767;
    set_cum_frames(0);
    s_snap.paused_frames = 0;
}

/* 一首歌从头开始: 环形缓冲清空, 上面那些也全部归零 */
bool stream_reset(void)
{
    cube_ringbuf_reset(s_st.ring);
    s_st.rd_abs = 0;
    song_state_reset();
    player_fade_in(&s_fade, 0, PL_FADEIN_FRAMES);   /* 新歌出声: 淡入 */
    return s_st.dec != NULL;
}

/* 暂停后从文件的某个字节接着播: 环清空、重新下载, 所以"这一段收了多少"从头数(否则段尾的位置算错,
 * 放完了也判定不出来 —— 2026-11-29 板上回归抓到的); 淡出按续播后的位置重新来(淡出到一半暂停了,
 * 续播后不该还是那么轻) */
void stream_seek(uint64_t byte_pos, uint64_t frames)
{
    cube_ringbuf_reset(s_st.ring);
    s_st.rd_abs = 0;
    s_cur.rx = 0;
    s_cur.start_abs = 0;
    s_cur.eof = false;
    s_cur.opens = 0;
    s_st.dec_bytes = byte_pos;
    set_cum_frames(frames);
    /* 续播也要先攒一点压缩数据(同起播); 出声时同样淡入 */
    s_st.prebuf = true;
    s_st.t_first_byte = 0;
    s_st.pending_len = 0;
    s_fade.out_on = false;                   /* 结尾淡出按续播后的位置重新来 */
    s_fade.out_gain_q15 = 32767;
    player_fade_in(&s_fade, frames, PL_FADEIN_FRAMES);   /* 续播出声: 同样淡入 */
}

/* 记下一首的歌单信息、地址 */
void seg_start(pl_seg_t *s, int32_t index, const ncm_song_info_t *info, const ncm_song_url_t *u,
                      int64_t url_at)
{
    memset(s, 0, sizeof(*s));
    s->index = index;
    s->song_id = info->id;
    s->duration_ms = info->duration_ms;
    if (u != NULL) {
        s->url = *u;
        s->url_at = url_at;
        s->trial = u->trial;
    }
}

void seg_close(pl_seg_t *s)
{
    if (s->http != NULL) {
        esp_http_client_cleanup(s->http);
        s->http = NULL;
    }
}

const char *pf_word(unsigned st)
{
    static const char *const w[] = { "没有", "取地址", "地址到手", "下载中", "收完" };
    return (st < 5) ? w[st] : "?";
}


/* ==================== HTTP ==================== */

/* 连 CDN, 从文件的第 from 个字节开始。成功返回句柄(读超时已压短); 失败返回 NULL, *status 是
 * HTTP 状态(0 = 连都没连上)。服务器不理 Range 时自己把前面那段跳过 */
esp_http_client_handle_t http_open(const char *url, uint64_t from, int *status)
{
    *status = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = PL_CONNECT_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = PL_HTTP_CHUNK,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == NULL) return NULL;
    esp_http_client_set_header(h, "User-Agent", PL_UA);
    char rh[40];
    if (from > 0 && player_range_header(rh, sizeof(rh), from)) {
        esp_http_client_set_header(h, "Range", rh);
    }
    esp_err_t err = esp_http_client_open(h, 0);
    int st = 0;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(h);
        st = esp_http_client_get_status_code(h);
    }
    if (err != ESP_OK || (st != 200 && st != 206)) {
        ESP_LOGW(TAG, "cdn: open failed (%s, http %d)", esp_err_to_name(err), st);
        esp_http_client_cleanup(h);
        *status = st;
        return NULL;
    }
    if (from > 0 && st == 200) {
        ESP_LOGI(TAG, "cdn: range ignored, skipping %" PRIu64 " bytes", from);
        uint64_t left = from;
        while (left > 0) {
            size_t want = (left < PL_HTTP_CHUNK) ? (size_t)left : PL_HTTP_CHUNK;
            int n = esp_http_client_read(h, (char *)s_st.chunk, (int)want);
            if (n <= 0) {
                esp_http_client_cleanup(h);
                *status = st;
                return NULL;
            }
            left -= (size_t)n;
        }
    }
    esp_http_client_set_timeout_ms(h, PL_READ_TIMEOUT_MS);
    *status = st;
    return h;
}


/* ==================== 取地址 ==================== */

/* 请 ncm 任务取一首歌的地址, 等结果(最多重试 PLAYER_MAX_RETRY 次)。结果按歌的 id 领取
 * (app_ncm_url_take): 上一轮等到超时之后才回来的结果也留着, 下一轮还是这首歌, 照样能用 */
int get_url(uint64_t song_id, ncm_url_result_t *r, pl_act_t *act, int32_t *next_index)
{
    for (unsigned attempt = 1; attempt <= PLAYER_MAX_RETRY; attempt++) {
        if (app_ncm_request_url(song_id) != ESP_OK) return PLURL_FAIL;
        int64_t deadline = now_us() + (int64_t)PL_URL_WAIT_MS * 1000;
        for (;;) {
            *act = poll_cmd(next_index);
            if (*act != PLACT_NONE) return PLURL_ACTED;
            if (now_us() > deadline) break;
            if (app_ncm_url_take(song_id, r)) {
                if (r->err == ESP_OK) return PLURL_OK;
                break;                              /* 请求本身失败: 等一等再试 */
            }
            *act = wait_cmd(100, next_index);       /* 还没回来: 等 100 毫秒(期间照看命令) */
            if (*act != PLACT_NONE) return PLURL_ACTED;
        }
        ESP_LOGW(TAG, "url: attempt %u failed", attempt);
        if (attempt < PLAYER_MAX_RETRY) {
            *act = wait_cmd(player_retry_wait_ms(attempt), next_index);
            if (*act != PLACT_NONE) return PLURL_ACTED;
        }
    }
    return PLURL_FAIL;
}


/* ==================== 预取下一首 ==================== */

/* 不要预取了(用户切歌 / 暂停 / 断线重连 / 预取自己失败): 关掉它的连接, 回到 OFF。
 * 盯的是哪一首、跳过了几首留着给主循环用(它接着从那一首往下播, 不重复置灰、重复提示)。
 * 环里已经收下的下一首数据不用管: 走到这里的路随后都会清环(回到主循环重新开始 / 续播重新下载) */
void prefetch_drop(void)
{
    seg_close(&s_pf.seg);
    if (s_pf.state != PF_OFF) {
        ESP_LOGI(TAG, "prefetch: 放弃(刚才在: %s)", pf_word(s_pf.state));
    }
    s_pf.state = PF_OFF;
}

/* 取地址的结果到了: 播不了就置灰、提示, 再往后找一首 */
void prefetch_not_playable(const ncm_song_url_t *u)
{
    app_ncm_lib_mark_unplayable((size_t)s_pf.seg.index);
    s_pf.skips++;
    ESP_LOGW(TAG, "prefetch: #%" PRId32 " not playable: code %d, type %s", s_pf.seg.index, u->code, u->type);
    publish((cube_player_state_t)s_snap.state, CUBE_PLAYER_TOAST_SKIP);

    int32_t next = s_pf.seg.index;
    bool more = player_prefetch_next(&next, s_cur.index, lib_count(), s_pf.skips);
    /* 歌单还在载入、往下找要绕回开头: 开头和当前这首之间可能还有没到的歌, 等放完了按原来的路走 */
    if (more && next < s_cur.index && app_ncm_lib_state() == CUBE_LIB_LOADING) more = false;
    const ncm_song_info_t *info = more ? app_ncm_lib_song((size_t)next) : NULL;
    if (info == NULL) {
        ESP_LOGW(TAG, "prefetch: 往后找不到能播的, 停手");
        prefetch_drop();
        return;
    }
    uint32_t skips = s_pf.skips;
    seg_start(&s_pf.seg, next, info, NULL, 0);
    s_pf.skips = skips;
    s_pf.attempt = 1;
    s_pf.asked_at = now_us();
    s_pf.retry_at = 0;
    s_pf.state = PF_ASKING;
    ESP_LOGI(TAG, "prefetch: 改取 #%" PRId32 " 的地址", next);
    (void)app_ncm_request_url(info->id);
}

void prefetch_begin(void)
{
    int32_t next = player_next_index(s_cur.index, lib_count());
    if (next < 0 || (next < s_cur.index && app_ncm_lib_state() == CUBE_LIB_LOADING)) return;
    const ncm_song_info_t *info = app_ncm_lib_song((size_t)next);
    if (info == NULL) return;
    uint64_t song_id = info->id;
    uint32_t duration_ms = info->duration_ms;
    memset(&s_pf, 0, sizeof(s_pf));
    s_pf.touched = true;
    s_pf.state = PF_ASKING;
    s_pf.attempt = 1;
    s_pf.seg.index = next;
    s_pf.seg.song_id = song_id;
    s_pf.seg.duration_ms = duration_ms;
    s_pf.t_begin = s_pf.asked_at = now_us();
    ESP_LOGI(TAG, "prefetch: 当前歌还剩 %" PRId64 " ms, 取 #%" PRId32 " 的地址", s_st.rem_dec_ms, next);
    if (app_ncm_request_url(song_id) != ESP_OK) prefetch_drop();
}

/* 连上预取的那一首(阻塞到连接建好; 这时当前歌已经收完, 环里还有它剩下的数据可以解) */
void prefetch_open(void)
{
    pl_seg_t *s = &s_pf.seg;
    if (player_url_stale(s->url.expi_s, (uint32_t)((now_us() - s->url_at) / 1000000))) {
        ESP_LOGW(TAG, "prefetch: 地址过期了, 不连了");
        prefetch_drop();
        return;
    }
    int status = 0;
    int64_t t0 = now_us();
    s->http = http_open(s->url.url, s->rx, &status);
    int64_t took_ms = (now_us() - t0) / 1000;
    if (s->http == NULL) {
        if (++s->opens >= PL_OPEN_MAX) {
            ESP_LOGW(TAG, "prefetch: 连不上下一首(http %d), 放弃", status);
            prefetch_drop();
            return;
        }
        s->retry_at = now_us() + (int64_t)player_retry_wait_ms(s->opens) * 1000;
        return;
    }
    s->last_data = now_us();
    s->retry_at = 0;
    s_pf.state = PF_LOADING;
    ESP_LOGI(TAG, "prefetch: 连上 #%" PRId32 "用了 %" PRId64 " ms, 开始下载", s->index, took_ms);
}

/* 每一圈: 看一眼取地址的结果; 该重试的、到点了就重试。不阻塞 */
void prefetch_tick(void)
{
    switch (s_pf.state) {
    case PF_OFF:
        /* 当前歌进了提前量就动手(每一次播放只动一次手; 放手之后 touched 仍为真, 不再动) */
        if (!s_debug_nopredict && !s_pf.touched && player_in_lead_window(s_st.rem_dec_ms, PL_NEXT_LEAD_MS)) {
            prefetch_begin();
        }
        break;
    case PF_ASKING: {
        ncm_url_result_t r;
        bool failed = false;
        if (app_ncm_url_take(s_pf.seg.song_id, &r)) {       /* 只领自己这首歌的结果 */
            if (r.err == ESP_OK) {
                if (!player_url_usable(&r.url)) {
                    prefetch_not_playable(&r.url);
                    break;
                }
                s_pf.seg.url = r.url;
                s_pf.seg.url_at = now_us();
                s_pf.seg.trial = r.url.trial;
                s_pf.state = PF_ARMED;
                ESP_LOGI(TAG, "prefetch: #%" PRId32 " 地址到手(等了 %" PRId64 " ms: type %s, br %d, %u 字节, %s)",
                         s_pf.seg.index, (now_us() - s_pf.asked_at) / 1000, r.url.type, r.url.br,
                         (unsigned)r.url.size, r.url.trial ? "只是试听片段" : "完整");
                break;
            }
            ESP_LOGW(TAG, "prefetch: url attempt %u failed (%s)", s_pf.attempt, esp_err_to_name(r.err));
            failed = true;
        } else if (now_us() - s_pf.asked_at >= (int64_t)PL_URL_WAIT_MS * 1000) {
            ESP_LOGW(TAG, "prefetch: url: no answer for %d ms", PL_URL_WAIT_MS);
            failed = true;
        }
        if (!failed) break;
        if (s_pf.retry_at == 0) {                    /* 这次请求失败了: 定一个再试的时刻 */
            if (s_pf.attempt >= PLAYER_MAX_RETRY) {
                ESP_LOGW(TAG, "prefetch: 取不到地址, 放弃");
                prefetch_drop();
                break;
            }
            s_pf.retry_at = now_us() + (int64_t)player_retry_wait_ms(s_pf.attempt) * 1000;
            break;
        }
        if (now_us() < s_pf.retry_at) break;         /* 还没到点 */
        s_pf.retry_at = 0;
        s_pf.attempt++;
        s_pf.asked_at = now_us();
        ESP_LOGI(TAG, "prefetch: 再取一次地址(第 %u 次)", s_pf.attempt);
        if (app_ncm_request_url(s_pf.seg.song_id) != ESP_OK) prefetch_drop();
        break;
    }
    default:
        break;      /* 地址到手: 等当前歌收完, 由 writer_step 去连; 下载中 / 收完: writer_step 在管 */
    }
}

/* 当前歌放完了, 下一首已经在环里: 直接接上 */
void adopt_prefetch(void)
{
    pl_seg_t next = s_pf.seg;                    /* 它的连接一起带过去(还在下的话) */
    memset(&s_pf, 0, sizeof(s_pf));              /* 这一首自己快放完时再动手 */

    ESP_LOGI(TAG, "song done: #%" PRId32 " %" PRIu64 " ms, rx %u bytes, bad frames %u, stack free %u",
             s_cur.index, s_st.cum_frames * 1000ULL / PL_RATE, (unsigned)s_cur.rx, (unsigned)s_st.bad_frames,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    seg_close(&s_cur);
    s_cur = next;
    song_state_reset();
    /* 环里已经有下一首的数据: 够就不等, 不够最多等 PL_PREBUF_WAIT_MS(这时上一首已经放完, 听的人在等) */
    s_st.t_first_byte = now_us();
    player_fade_in(&s_fade, 0, PL_FADEIN_FRAMES);          /* 接上的这首出声: 同样淡入 */

    const ncm_song_info_t *info = app_ncm_lib_song((size_t)s_cur.index);
    {
        /* 环里已有的够放多久: 按字节比例折算 */
        int64_t sec = (s_cur.url.size > 0 && s_cur.duration_ms > 0)
                          ? (int64_t)((uint64_t)s_cur.rx * s_cur.duration_ms / s_cur.url.size / 1000) : -1;
        ESP_LOGI(TAG, "gapless: 接上 #%" PRId32 " (环里已有 %u 字节, 约 %" PRId64 " 秒, %s)", s_cur.index,
                 (unsigned)s_cur.rx, sec, s_cur.eof ? "整首都在" : "还在下");
    }
    ESP_LOGI(TAG, "play #%" PRId32 " id %" PRIu64 " \"%s\" - %s (%" PRIu32 " ms)", s_cur.index, s_cur.song_id,
             info != NULL ? info->name : "?", info != NULL ? info->artist : "?", s_cur.duration_ms);
    s_want_pause = false;
    publish(CUBE_PLAYER_LOADING, s_cur.trial ? CUBE_PLAYER_TOAST_TRIAL : CUBE_PLAYER_TOAST_NONE);
}


/* ==================== 读网络 ==================== */

/* 读一段连接的数据进环形缓冲。同一时刻只读一条: 当前歌的连接开着就读它, 否则读预取的;
 * 两条都没开、当前歌又收完了, 该轮到预取的那首(去连它)。
 * 返回 PLW_DATA = 写进去数据 / 收完了; PLW_STALL = 当前歌这条连接停滞了(要重连) */
int writer_step(void)
{
    pl_seg_t *s = NULL;
    bool cur = false;
    if (s_cur.http != NULL) {
        s = &s_cur;
        cur = true;
    } else if (s_pf.seg.http != NULL) {
        s = &s_pf.seg;
    } else {
        if (s_cur.eof && s_pf.state == PF_ARMED && now_us() >= s_pf.seg.retry_at) prefetch_open();
        return PLW_IDLE;
    }
    size_t room = PL_NET_RING_BYTES - (size_t)cube_ringbuf_available(s_st.ring);
    if (room < PL_HTTP_CHUNK) return PLW_IDLE;

    int64_t tr = now_us();
    int n = esp_http_client_read(s->http, (char *)s_st.chunk, PL_HTTP_CHUNK);
    player_diag_note_read(tr);
    if (n > 0) {
        if (s->rx == 0) s->start_abs = wr_abs();          /* 这一段从环里现在的末尾开始 */
        (void)cube_ringbuf_write(s_st.ring, s_st.chunk, (size_t)n);
        s->rx += (uint32_t)n;
        s->last_data = now_us();
        player_diag_note_rx(n, s->rx);        /* 读取长短的统计、排障抓取(都关着的时候几乎不花时间) */
        if (cur && s_st.t_first_byte == 0) s_st.t_first_byte = now_us();
        if (cur && s_st.t_start == 0) s_st.t_start = now_us();
        return PLW_DATA;
    }
    if (esp_http_client_is_complete_data_received(s->http)) {
        ESP_LOGI(TAG, "cdn: #%" PRId32 " 收完, 这一次收了 %" PRIu32 " 字节", s->index, s->rx);
        seg_close(s);
        s->eof = true;
        return PLW_DATA;
    }
    /* 没收全就断了 / 读超时: 这么久一个字节都没有算断线 */
    if (now_us() - s->last_data > (int64_t)PL_STALL_MS * 1000) {
        if (cur) return PLW_STALL;
        ESP_LOGW(TAG, "prefetch: 下一首的读流停了, 放弃预取");
        prefetch_drop();
    }
    return PLW_IDLE;
}
