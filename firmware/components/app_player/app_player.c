/*
 * app_player.c —— 播放器(DESIGN.md §5.4)
 *
 * 一个任务(栈在 PSRAM)做完一首歌的全部环节:
 *   取地址(请 ncm 任务代取) → 连 CDN(GET; 续播带 Range) → 压缩数据进环形缓冲(PSRAM)
 *   → 逐帧解 MP3(minimp3) → 重采样到 48k → 推混音器(AUDIO_SRC_NET 音源)
 * 读网络和解码在同一个循环里交替做: 混音器里的 PCM 有空位就解码, 环形缓冲有空位就读网络,
 * 都满了就等几毫秒 —— 下载节奏由 TCP 自己的流控跟着播放速度走, 所以不需要第二个任务。
 * 混音器的音源按"不可阻塞"配(它的阻塞等待中途停不下来), 这里自己看水位、放得下多少写多少。
 *
 * 可中止: 循环每一圈都看一眼命令队列; 连接建好之后把读超时压到几百毫秒, 免得一条命令等太久。
 * 续播: 每解一帧记一笔定位点(累计输出帧号 ↔ 文件字节位置); 暂停 / 断线 / 地址过期之后,
 *       从"已经播出去的位置"对应的字节重新连。
 *
 * 不碰闪存: 这个任务的栈在 PSRAM(登录 cookie 由 ncm 任务去取, 这里不读 NVS)。
 * 日志不打播放地址(地址带签名参数)。
 */
#include "app_player.h"
#include "player_logic.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"    /* xTaskCreatePinnedToCoreWithCaps(PSRAM 栈) */
#include "freertos/queue.h"
#include "freertos/task.h"

#include "cubecore.h"
#include "mp3dec.h"
#include "audio_mixer.h"
#include "app_ncm.h"

static const char *TAG = "player";

/* ---- 缓冲与节奏(都在 PSRAM; 数字见 docs/内存预算表.md) ---- */
#define PL_NET_RING_BYTES    (2u * 1024 * 1024)   /* 压缩数据环形缓冲: 320k 码率约 50 秒 */
#define PL_PCM_BUFFER_MS     3000                 /* 混音器里这首歌的 PCM(576KB) */
#define PL_PCM_PREFILL_MS    800                  /* 攒够这么久才开始出声 */
#define PL_PENDING_BYTES     (64u * 1024)         /* 解码前的线性缓冲(网络块尾部的半帧留在这里) */
#define PL_HTTP_CHUNK        16384
#define PL_CONNECT_TIMEOUT_MS 10000
#define PL_READ_TIMEOUT_MS   300                  /* 读数据的超时: 循环靠它保持可中止 */
#define PL_STALL_MS          15000                /* 这么久一个字节都没收到 → 按断线处理 */
#define PL_ANCHORS_N         256                  /* 定位点: 约 7 秒(44.1k 一帧 26 毫秒) */
#define PL_URL_WAIT_MS       30000                /* 等取地址结果的上限 */
#define PL_OPEN_MAX          4                    /* 连 CDN 连不上, 最多试几次 */
#define PL_MIXER_FRAME_BYTES (48 * 10 * 2 * 2)    /* 混音器一拍(10ms)的字节数 */
#define PL_PCM_CAP_BYTES     ((size_t)PL_PCM_BUFFER_MS * 48 * 2 * 2)
#define PL_FRAME_MAX_FRAMES  1728                 /* 一帧 MP3 最多解出多少帧 48k(32k 码流 × 1.5) */
#define PL_RS_OUT_FRAMES     2048
#define PL_UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) " \
               "Chrome/124.0.0.0 Safari/537.36"

/* ---- 命令 ---- */
enum { PL_CMD_PLAY = 1, PL_CMD_TOGGLE, PL_CMD_NEXT, PL_CMD_PREV, PL_CMD_STOP };
typedef struct {
    uint8_t  cmd;
    int32_t  index;
} pl_qmsg_t;

/* 一条命令让当前这首歌怎么着: 不变 / 换成 next_index 那首 / 停 */
typedef enum { PLACT_NONE = 0, PLACT_SWITCH, PLACT_STOP } pl_act_t;

static QueueHandle_t s_q;
static TaskHandle_t  s_task;
static audio_source_handle_t s_src;
static unsigned s_stack_hw = 0xFFFFFFFFu;

static struct {
    cube_ringbuf_handle_t ring;
    uint8_t   *chunk;                  /* HTTP 读块 */
    uint8_t   *pending;
    size_t     pending_len;
    int16_t   *pcm;                    /* minimp3 输出(一帧) */
    int16_t   *rs_out;                 /* 重采样输出(不能原地: 升采样会盖住没读的输入) */
    HMP3Decoder dec;
    cube_resampler_t rs;
    int        rs_rate;                /* 重采样器现在的输入采样率; 0 = 还没用 */
    bool       rs_mono;
    player_anchor_t *anchors;            /* PL_ANCHORS_N 个, PSRAM(见 bufs_ready) */
    player_anchors_t an;
    uint64_t   dec_bytes;              /* 解码器一共吃掉的字节 = 现在在文件的第几个字节 */
    uint64_t   cum_frames;             /* 一共推给混音器的帧数 */
    uint32_t   rx_bytes;               /* 这一首歌一共从网络收了多少字节(诊断) */
    uint32_t   bad_frames;             /* 解不出来的帧(诊断) */
} s_st;

/* 当前这首歌(只有播放器任务改) */
static int32_t  s_cur_index = -1;
static uint32_t s_cur_duration_ms;
static bool     s_want_pause;          /* 播放中收到"暂停": 下一圈循环就办 */
static bool     s_paused;
static uint64_t s_resume_from;         /* 续播要用的文件字节位置 */
static uint64_t s_resume_frames;
static volatile bool s_debug_drop;     /* 调试: 下一圈循环假装断线(验证续播路径) */

/* 给别的任务读的快照 */
static portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint8_t  state;
    int32_t  index;
    uint32_t duration_ms;
    uint64_t frames;                   /* cum_frames 的快照(每推一次 PCM 更新) */
    uint64_t paused_frames;            /* 暂停那一刻已经播出去的帧数 */
    bool     active;                   /* 音源是不是在出声 */
} s_snap;

/* ==================== 小工具 ==================== */

static const char *state_word(cube_player_state_t st)
{
    switch (st) {
    case CUBE_PLAYER_IDLE:    return "idle";
    case CUBE_PLAYER_LOADING: return "loading";
    case CUBE_PLAYER_PLAYING: return "playing";
    case CUBE_PLAYER_PAUSED:  return "paused";
    default:                  return "?";
    }
}

static void publish(cube_player_state_t st, cube_player_toast_t toast)
{
    cube_player_evt_t e = { .state = (uint8_t)st, .toast = (uint8_t)toast,
                            .index = s_cur_index, .duration_ms = s_cur_duration_ms };
    taskENTER_CRITICAL(&s_snap_mux);
    s_snap.state = (uint8_t)st;
    s_snap.index = s_cur_index;
    s_snap.duration_ms = s_cur_duration_ms;
    taskEXIT_CRITICAL(&s_snap_mux);
    static const char *const toast_word[] = { "", " (toast: 跳过)", " (toast: 网络)", " (toast: 都播不了)",
                                              " (toast: 试听)" };
    ESP_LOGI(TAG, "state: %s%s (#%" PRId32 ")", state_word(st),
             (unsigned)toast < 5 ? toast_word[toast] : "", s_cur_index);
    cube_event_publish(CUBE_EVT_PLAYER, &e, sizeof(e));
}

static void source_on(void)
{
    audio_mixer_set_source_active(s_src, true);
    s_snap.active = true;
}

static void source_off(void)
{
    audio_mixer_set_source_active(s_src, false);   /* 顺手清掉里面剩的 PCM */
    s_snap.active = false;
}


/* 已经播出去的帧数(暂停后取暂停那一刻记下的数) */
static uint64_t played_frames(void)
{
    if (!s_snap.active) return s_snap.paused_frames;
    uint64_t cum;
    taskENTER_CRITICAL(&s_snap_mux);
    cum = s_snap.frames;
    taskEXIT_CRITICAL(&s_snap_mux);
    return player_played_frames(cum, audio_mixer_source_buffered(s_src));
}

static uint32_t position_ms(void)
{
    return (uint32_t)(played_frames() * 1000ULL / CONFIG_ESP_POD_MIXER_RATE);
}

/* 停音源之前先记下已经播出去的帧数(停了之后缓冲被清掉, 就算不出来了) */
static void source_off_paused(void)
{
    s_snap.paused_frames = played_frames();
    source_off();
}

static size_t pcm_free(void)
{
    size_t used = audio_mixer_source_buffered(s_src);
    return (used < PL_PCM_CAP_BYTES) ? PL_PCM_CAP_BYTES - used : 0;
}

static void set_cum_frames(uint64_t v)
{
    s_st.cum_frames = v;
    taskENTER_CRITICAL(&s_snap_mux);
    s_snap.frames = v;
    taskEXIT_CRITICAL(&s_snap_mux);
}


/* ==================== 缓冲 ==================== */

/* 全部就绪才返回 true(第一次播放时分配, 之后常驻) */
static bool bufs_ready(void)
{
    if (s_st.ring == NULL) s_st.ring = cube_ringbuf_create(PL_NET_RING_BYTES);
    return s_st.ring != NULL &&
           cube_psram_static((void **)&s_st.anchors, sizeof(player_anchor_t) * PL_ANCHORS_N) != NULL &&
           cube_psram_static((void **)&s_st.chunk, PL_HTTP_CHUNK) != NULL &&
           cube_psram_static((void **)&s_st.pending, PL_PENDING_BYTES) != NULL &&
           cube_psram_static((void **)&s_st.pcm, 1152 * 2 * sizeof(int16_t)) != NULL &&
           cube_psram_static((void **)&s_st.rs_out, PL_RS_OUT_FRAMES * 2 * sizeof(int16_t)) != NULL;
}

/* 一首歌从头开始: 解码器、重采样器、定位点、缓冲全部归零 */
static bool stream_reset(void)
{
    if (s_st.dec != NULL) MP3FreeDecoder(s_st.dec);
    s_st.dec = MP3InitDecoder();
    cube_ringbuf_reset(s_st.ring);
    s_st.pending_len = 0;
    s_st.rs_rate = 0;
    player_anchors_reset(&s_st.an);
    s_st.dec_bytes = 0;
    s_st.rx_bytes = 0;
    s_st.bad_frames = 0;
    set_cum_frames(0);
    s_snap.paused_frames = 0;
    return s_st.dec != NULL;
}

/* 从文件的某个字节接着播(暂停后续播 / 断线重连): 之后收到的数据都从那里开始 */
static void stream_seek(uint64_t byte_pos, uint64_t frames)
{
    cube_ringbuf_reset(s_st.ring);
    s_st.pending_len = 0;
    s_st.dec_bytes = byte_pos;
    set_cum_frames(frames);
}

/* ==================== 解码 ==================== */

/* 解一帧 MP3 → 重采样 → 推混音器。调用前要确认混音器里放得下一整帧 */
static void decode_one(const uint8_t **pp, int *plen, size_t *consumed, size_t *out_frames)
{
    *consumed = 0;
    *out_frames = 0;
    uint64_t pos_before = s_st.dec_bytes;
    uint64_t frames_before = s_st.cum_frames;
    uint8_t *rp = (uint8_t *)*pp;
    int left = *plen;
    int rc = MP3Decode(s_st.dec, &rp, &left, s_st.pcm, 0);
    if (rc == ERR_MP3_INDATA_UNDERFLOW) return;         /* 半帧: 不消耗输入, 等数据 */
    *consumed = (size_t)(rp - (uint8_t *)*pp);
    *pp = rp;
    *plen = left;
    if (rc != ERR_MP3_NONE || *consumed == 0) {
        s_st.bad_frames++;
        return;
    }
    MP3FrameInfo fi;
    MP3GetLastFrameInfo(s_st.dec, &fi);
    int ch = (fi.nChans == 1 || fi.nChans == 2) ? fi.nChans : 2;
    if (fi.outputSamps <= 0 || fi.samprate <= 0) return;
    size_t in_frames = (size_t)fi.outputSamps / (size_t)ch;

    if (s_st.rs_rate != fi.samprate || s_st.rs_mono != (ch == 1)) {
        cube_resampler_init(&s_st.rs, (float)fi.samprate, (float)CONFIG_ESP_POD_MIXER_RATE);
        s_st.rs_rate = fi.samprate;
        s_st.rs_mono = (ch == 1);
        if (s_st.cum_frames == 0) {
            ESP_LOGI(TAG, "stream: %d Hz %d ch, %d kbps", fi.samprate, ch, fi.bitrateKbps);
        }
    }
    size_t n = s_st.rs_mono
                   ? cube_resampler_process_mono_to_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                           PL_RS_OUT_FRAMES)
                   : cube_resampler_process_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                   PL_RS_OUT_FRAMES);
    if (n == 0) return;
    if (n > PL_RS_OUT_FRAMES) n = PL_RS_OUT_FRAMES;

    player_anchors_push(&s_st.an, frames_before, pos_before);
    s_st.dec_bytes = pos_before + *consumed;
    set_cum_frames(frames_before + n);
    size_t bytes = n * 2 * sizeof(int16_t);
    size_t got = audio_mixer_source_write(s_src, s_st.rs_out, bytes, 0);
    if (got != bytes) {
        ESP_LOGW(TAG, "pcm: mixer had no room (%u of %u bytes dropped)", (unsigned)(bytes - got),
                 (unsigned)bytes);
    }
}

/* 把环形缓冲里已有的数据尽量解码, 直到混音器快满。返回是否解出了东西。
 * eof: 网络这边已经收完, 解完这些就没有了(放行"只够放一帧"的情形) */
static bool decode_some(bool eof)
{
    bool any = false;
    for (;;) {
        size_t free = pcm_free();
        if (free < PL_FRAME_MAX_FRAMES * 4) break;
        if (!eof && free < PL_FRAME_MAX_FRAMES * 4 + 1024) break;
        /* pending 里的数据先补足 */
        if (s_st.pending_len < PL_PENDING_BYTES) {
            size_t got = cube_ringbuf_read(s_st.ring, s_st.pending + s_st.pending_len,
                                           PL_PENDING_BYTES - s_st.pending_len);
            s_st.pending_len += got;
        }
        if (s_st.pending_len < 4) break;

        const uint8_t *rp = s_st.pending;
        int left = (int)s_st.pending_len;
        int sync = MP3FindSyncWord(rp, left);
        if (sync < 0) {
            /* 一段里连同步字都没有(ID3 封面之类): 全丢掉, 但留下最后 1 个字节(可能和下一块拼成同步字) */
            s_st.pending_len = (s_st.pending_len > 0) ? 1 : 0;
            if (s_st.pending_len == 1) s_st.pending[0] = rp[left - 1];
            continue;
        }
        if (sync > 0) {
            memmove(s_st.pending, s_st.pending + sync, (size_t)(left - sync));
            s_st.pending_len -= (size_t)sync;
            continue;
        }
        size_t consumed = 0, frames = 0;
        const uint8_t *p = s_st.pending;
        int len = (int)s_st.pending_len;
        decode_one(&p, &len, &consumed, &frames);
        if (consumed == 0) {
            if (s_st.pending_len >= PL_PENDING_BYTES) {
                /* 缓冲满了还是认不出一帧: 扔掉前半截, 别卡死 */
                ESP_LOGW(TAG, "decode: no frame in %u bytes, discarding half", (unsigned)s_st.pending_len);
                s_st.pending_len -= PL_PENDING_BYTES / 2;
                memmove(s_st.pending, s_st.pending + PL_PENDING_BYTES / 2, s_st.pending_len);
                continue;
            }
            break;                                       /* 等更多数据 */
        }
        s_st.pending_len -= consumed;
        memmove(s_st.pending, s_st.pending + consumed, s_st.pending_len);
        if (frames != 0) any = true;
    }
    return any;
}

/* ==================== HTTP ==================== */

/* 连 CDN, 从文件的第 from 个字节开始。成功返回句柄(读超时已压短); 失败返回 NULL, *status 是
 * HTTP 状态(0 = 连都没连上)。服务器不理 Range 时自己把前面那段跳过 */
static esp_http_client_handle_t http_open(const char *url, uint64_t from, int *status)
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

/* ==================== 命令 ==================== */

static uint32_t lib_count(void)
{
    return (uint32_t)app_ncm_lib_count();
}

/* 办一条命令。暂停 / 续播就地办; 其余的告诉调用方"换歌"还是"停" */
static pl_act_t apply_cmd(const pl_qmsg_t *m, int32_t *next_index)
{
    switch (m->cmd) {
    case PL_CMD_STOP:
        return PLACT_STOP;
    case PL_CMD_PLAY:
        *next_index = m->index;
        return PLACT_SWITCH;
    case PL_CMD_NEXT:
        *next_index = player_next_index(s_cur_index, lib_count());
        return (*next_index < 0) ? PLACT_STOP : PLACT_SWITCH;
    case PL_CMD_PREV: {
        uint64_t f = s_paused ? s_snap.paused_frames : played_frames();
        uint32_t pos = (uint32_t)(f * 1000ULL / CONFIG_ESP_POD_MIXER_RATE);
        *next_index = player_prev_index(s_cur_index, lib_count(), pos);
        return (*next_index < 0) ? PLACT_STOP : PLACT_SWITCH;
    }
    case PL_CMD_TOGGLE:
        if (s_paused) {
            player_anchor_t a = { 0, 0 };
            (void)player_anchors_find(&s_st.an, s_snap.paused_frames, &a);
            s_resume_from = a.byte_pos;
            s_resume_frames = a.frames;
            s_paused = false;
            ESP_LOGI(TAG, "resume at %" PRIu64 " ms (byte %" PRIu64 ")",
                     (s_snap.paused_frames * 1000ULL / CONFIG_ESP_POD_MIXER_RATE), a.byte_pos);
        } else {
            s_want_pause = true;              /* 正在播: 这一圈循环做完就暂停 */
        }
        return PLACT_NONE;
    default:
        return PLACT_NONE;
    }
}

/* 看一眼命令队列(不等)。返回非 NONE = 当前这首歌别再播了 */
static pl_act_t poll_cmd(int32_t *next_index)
{
    pl_qmsg_t m;
    while (xQueueReceive(s_q, &m, 0) == pdTRUE) {
        pl_act_t a = apply_cmd(&m, next_index);
        if (a != PLACT_NONE) return a;
    }
    return PLACT_NONE;
}

/* 等 ms 毫秒, 期间照看命令。返回非 NONE = 有人下了别的命令 */
static pl_act_t wait_cmd(uint32_t ms, int32_t *next_index)
{
    for (uint32_t left = ms; left > 0; left -= 50) {
        vTaskDelay(pdMS_TO_TICKS(left < 50 ? left : 50));
        pl_act_t a = poll_cmd(next_index);
        if (a != PLACT_NONE) return a;
    }
    return PLACT_NONE;
}

/* 暂停: 停音源、记下位置, 然后停在这里等下一条命令(续播 / 换歌 / 停)。
 * 返回 NONE = 已经续播(调用方从 s_resume_from 接着播); 其他 = 换歌 / 停 */
static pl_act_t do_pause(int32_t *next_index)
{
    s_want_pause = false;
    source_off_paused();
    s_paused = true;
    publish(CUBE_PLAYER_PAUSED, CUBE_PLAYER_TOAST_NONE);
    for (;;) {
        pl_qmsg_t m;
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) continue;
        pl_act_t a = apply_cmd(&m, next_index);
        if (!s_paused || a != PLACT_NONE) return a;
    }
}

/* 放完最后一点: 等混音器把剩下的 PCM 放完(不足一拍就算完), 期间照看命令 */
static pl_act_t drain(int32_t *next_index)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)(PL_PCM_BUFFER_MS + 1000) * 1000;
    for (;;) {
        pl_act_t a = poll_cmd(next_index);
        if (a != PLACT_NONE) return a;
        s_want_pause = false;                       /* 都放完了才来的"暂停": 不理 */
        if (audio_mixer_source_buffered(s_src) < PL_MIXER_FRAME_BYTES) return PLACT_NONE;
        if (esp_timer_get_time() > deadline) return PLACT_NONE;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ==================== 取地址 ==================== */

enum { PLURL_OK = 0, PLURL_FAIL = -1, PLURL_ACTED = 1 };

/* 请 ncm 任务取一首歌的地址, 等结果(最多重试 PLAYER_MAX_RETRY 次) */
static int get_url(uint64_t song_id, ncm_url_result_t *r, pl_act_t *act, int32_t *next_index)
{
    for (unsigned attempt = 1; attempt <= PLAYER_MAX_RETRY; attempt++) {
        if (app_ncm_request_url(song_id) != ESP_OK) return PLURL_FAIL;
        int64_t deadline = esp_timer_get_time() + (int64_t)PL_URL_WAIT_MS * 1000;
        for (;;) {
            *act = poll_cmd(next_index);
            if (*act != PLACT_NONE) return PLURL_ACTED;
            if (esp_timer_get_time() > deadline) break;
            if (!app_ncm_url_result(r, pdMS_TO_TICKS(100))) continue;
            if (r->song_id != song_id) continue;    /* 上一次等到超时后迟到的结果: 丢掉 */
            if (r->err == ESP_OK) return PLURL_OK;
            break;                                  /* 请求本身失败: 等一等再试 */
        }
        ESP_LOGW(TAG, "url: attempt %u failed", attempt);
        if (attempt < PLAYER_MAX_RETRY) {
            *act = wait_cmd(player_retry_wait_ms(attempt), next_index);
            if (*act != PLACT_NONE) return PLURL_ACTED;
        }
    }
    return PLURL_FAIL;
}

/* ==================== 播一首歌 ==================== */

enum { PLR_EOF = 0, PLR_ACTED = 1, PLR_STALLED = 2, PLR_PAUSED = 3, PLR_NETERR = -1 };

/* 读流 + 解码的主循环, 直到放完 / 收到命令 / 断线。eof 之后把解出来的都放完才回 EOF */
static int pump(esp_http_client_handle_t http, pl_act_t *act, int32_t *next_index)
{
    int64_t last_data = esp_timer_get_time();
    bool eof = false;
    for (;;) {
        *act = poll_cmd(next_index);
        if (*act != PLACT_NONE) return PLR_ACTED;
        if (s_want_pause) return PLR_PAUSED;
        if (s_debug_drop) {
            s_debug_drop = false;
            ESP_LOGW(TAG, "cdn: (debug) simulated drop");
            return PLR_STALLED;
        }

        bool progressed = false;
        if (decode_some(eof)) progressed = true;

        if (!eof) {
            size_t used = cube_ringbuf_available(s_st.ring);
            if (PL_NET_RING_BYTES - used >= PL_HTTP_CHUNK) {
                int n = esp_http_client_read(http, (char *)s_st.chunk, PL_HTTP_CHUNK);
                if (n > 0) {
                    s_st.rx_bytes += (uint32_t)cube_ringbuf_write(s_st.ring, s_st.chunk, (size_t)n);
                    last_data = esp_timer_get_time();
                    progressed = true;
                    if (s_snap.state == CUBE_PLAYER_LOADING) publish(CUBE_PLAYER_PLAYING, CUBE_PLAYER_TOAST_NONE);
                } else if (esp_http_client_is_complete_data_received(http)) {
                    eof = true;
                } else if ((esp_timer_get_time() - last_data) / 1000 > PL_STALL_MS) {
                    ESP_LOGW(TAG, "cdn: no data for %d ms", PL_STALL_MS);
                    return PLR_STALLED;
                }
            }
        } else if (!progressed && pcm_free() >= PL_FRAME_MAX_FRAMES * 4) {
            return PLR_EOF;        /* 网络收完了, 混音器有空位却什么都解不出来: 尾巴上只剩半帧 / 垃圾 */
        }
        if (!progressed) vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* 播一首歌。返回 0 = 放完了; 1 = 收到了换歌 / 停止的命令(*act / *next_index); -1 = 网络不行, 放弃 */
static int play_song(uint64_t song_id, ncm_song_url_t *u, int64_t url_at,
                     pl_act_t *act, int32_t *next_index)
{
    if (!stream_reset()) {
        ESP_LOGE(TAG, "decoder init failed");
        return -1;
    }
    uint64_t from = 0;
    unsigned opens = 0, stalls = 0;
    for (;;) {
        /* 地址要过期了(暂停久了 / 断了一会儿): 重新取 */
        if (player_url_stale(u->expi_s, (uint32_t)((esp_timer_get_time() - url_at) / 1000000))) {
            ncm_url_result_t r;
            ESP_LOGI(TAG, "url: stale, refreshing");
            int rc = get_url(song_id, &r, act, next_index);
            if (rc == PLURL_ACTED) return 1;
            if (rc == PLURL_FAIL || !player_url_usable(&r.url)) return -1;
            *u = r.url;
            url_at = esp_timer_get_time();
        }
        int status = 0;
        esp_http_client_handle_t http = http_open(u->url, from, &status);
        if (http == NULL) {
            if ((status == 403 || status == 404) && from > 0) {   /* 地址失效: 续播时才换新的重试 */
                url_at = 0;
                continue;
            }
            if (++opens > PL_OPEN_MAX) return -1;
            *act = wait_cmd(player_retry_wait_ms(opens), next_index);
            if (*act != PLACT_NONE) return 1;
            continue;
        }
        source_on();
        if (s_snap.state == CUBE_PLAYER_PAUSED) publish(CUBE_PLAYER_PLAYING, CUBE_PLAYER_TOAST_NONE);
        int rc = pump(http, act, next_index);
        esp_http_client_cleanup(http);
        switch (rc) {
        case PLR_EOF:
            ESP_LOGI(TAG, "song done: %" PRIu64 " ms, rx %u bytes, bad frames %u, stack free %u",
                     s_st.cum_frames * 1000ULL / CONFIG_ESP_POD_MIXER_RATE, (unsigned)s_st.rx_bytes,
                     (unsigned)s_st.bad_frames, (unsigned)uxTaskGetStackHighWaterMark(NULL));
            *act = drain(next_index);
            source_off();
            return (*act == PLACT_NONE) ? 0 : 1;
        case PLR_ACTED:
            source_off();
            return 1;
        case PLR_PAUSED:
            *act = do_pause(next_index);
            if (*act != PLACT_NONE) return 1;
            from = s_resume_from;                            /* 续播: 从暂停那一刻在播的那一帧重新连 */
            stream_seek(from, s_resume_frames);
            stalls = 0;
            continue;
        case PLR_STALLED:
        default:
            /* 断线: 手里已经收到的数据(pending + 环形缓冲里的, 从解码器现在的位置起连续)接着用,
             * 只从它们之后接着下 */
            if (++stalls > PLAYER_MAX_RETRY) return -1;
            from = s_st.dec_bytes + s_st.pending_len + cube_ringbuf_available(s_st.ring);
            if (u->size > 0 && from >= u->size) {            /* 整个文件都到手了: 当作放完 */
                ESP_LOGI(TAG, "cdn: stalled at end of file, treating as done");
                *act = drain(next_index);
                source_off();
                return (*act == PLACT_NONE) ? 0 : 1;
            }
            ESP_LOGW(TAG, "cdn: resuming at byte %" PRIu64 " (have %u beyond decoder)", from,
                     (unsigned)(from - s_st.dec_bytes));
            *act = wait_cmd(player_retry_wait_ms(stalls), next_index);
            if (*act != PLACT_NONE) {
                source_off();
                return 1;
            }
            continue;
        }
    }
}

/* 从第 index 首开始, 按列表循环一首首播, 直到放完一轮 / 用户停 / 出错 */
static void play_from(int32_t index)
{
    if (!bufs_ready()) {
        ESP_LOGE(TAG, "no memory for buffers");
        publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_NET);
        return;
    }
    s_st.an.a = s_st.anchors;
    s_st.an.cap = PL_ANCHORS_N;

    unsigned skips = 0;
    int32_t cur = index;
    int32_t next_index = -1;
    pl_act_t act = PLACT_NONE;
    while (app_ncm_lib_state() == CUBE_LIB_READY || app_ncm_lib_state() == CUBE_LIB_LOADING) {
        if ((uint32_t)cur >= lib_count()) break;
        const ncm_song_info_t *info = app_ncm_lib_song(cur);
        if (info == NULL) break;
        s_cur_index = cur;
        s_cur_duration_ms = info->duration_ms;
        s_want_pause = false;
        s_paused = false;
        publish(CUBE_PLAYER_LOADING, CUBE_PLAYER_TOAST_NONE);
        ESP_LOGI(TAG, "play #%" PRId32 " id %" PRIu64 " \"%s\" - %s (%" PRIu32 " ms, fee %d)", cur,
                 info->id, info->name, info->artist, info->duration_ms, info->fee);

        ncm_url_result_t r;
        int rc = get_url(info->id, &r, &act, &next_index);
        if (rc == PLURL_ACTED) {
            if (act == PLACT_STOP) break;
            cur = next_index;
            continue;
        }
        if (rc == PLURL_FAIL) {
            ESP_LOGW(TAG, "url: giving up");
            publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_NET);
            return;
        }
        if (!player_url_usable(&r.url)) {
            /* 播不了: 置灰、跳下一首并提示(DESIGN.md §5.4: 不绕过 VIP / 版权限制) */
            app_ncm_lib_mark_unplayable(cur);
            skips++;
            ESP_LOGW(TAG, "#%" PRId32 " not playable: code %d, type %s", cur, r.url.code, r.url.type);
            if (player_skip_limit_reached(skips)) {
                publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_ALL_SKIP);
                return;
            }
            publish(CUBE_PLAYER_LOADING, CUBE_PLAYER_TOAST_SKIP);
            cur = player_next_index(cur, lib_count());
            continue;
        }
        skips = 0;
        int64_t url_at = esp_timer_get_time();
        if (r.url.trial) publish(CUBE_PLAYER_LOADING, CUBE_PLAYER_TOAST_TRIAL);

        ncm_song_url_t u = r.url;
        rc = play_song(info->id, &u, url_at, &act, &next_index);
        if (rc == 1) {
            if (act == PLACT_STOP) break;
            cur = next_index;
            continue;
        }
        if (rc == -1) {
            ESP_LOGW(TAG, "stream: giving up");
            publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_NET);
            return;
        }
        cur = player_next_index(cur, lib_count());
        if (cur < 0) break;
    }
    publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_NONE);
}

static void player_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "player task up (stack %d in PSRAM)", CUBE_TASK_PLAYER_STACK);
    pl_qmsg_t m;
    for (;;) {
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) continue;
        if (m.cmd == PL_CMD_PLAY) {
            play_from(m.index);
        }
        /* 其他命令在播放的过程中就地办; 没在播的时候到了就丢掉 */
        unsigned hw = (unsigned)uxTaskGetStackHighWaterMark(NULL);
        if (hw < s_stack_hw) s_stack_hw = hw;
    }
}

/* 歌单没了(退出登录 / 载入失败 / 空歌单): 停。(载入中的进度事件不管: 那时已经到的歌可以播) */
static void player_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (id != CUBE_EVT_LIBRARY || data == NULL || len != sizeof(cube_library_evt_t)) return;
    const cube_library_evt_t *e = data;
    if ((e->state == CUBE_LIB_NONE || e->state == CUBE_LIB_ERROR || e->state == CUBE_LIB_EMPTY) &&
        s_snap.state != CUBE_PLAYER_IDLE) {
        pl_qmsg_t m = { .cmd = PL_CMD_STOP };
        (void)xQueueSend(s_q, &m, 0);
    }
}

/* ==================== 对外接口 ==================== */

esp_err_t app_player_start(void)
{
    if (s_task != NULL) return ESP_OK;
    audio_source_cfg_t cfg = {
        .name = "net",
        .type = AUDIO_SRC_NET,
        .buffer_ms = PL_PCM_BUFFER_MS,
        .prefill_ms = PL_PCM_PREFILL_MS,
        .blocking = false,          /* 播放器自己看水位, 写得进多少写多少 */
    };
    s_src = audio_mixer_add_source(&cfg);
    if (s_src == NULL) return ESP_ERR_NO_MEM;
    s_q = xQueueCreate(8, sizeof(pl_qmsg_t));
    if (s_q == NULL) return ESP_ERR_NO_MEM;
    if (cube_event_subscribe(player_evt, NULL) != ESP_OK) return ESP_ERR_NO_MEM;
    /* 栈在 PSRAM(见 cube_tasks.h): 这个任务只做网络读写和解码, 不碰闪存 */
    if (xTaskCreatePinnedToCoreWithCaps(player_task, CUBE_TASK_PLAYER_NAME, CUBE_TASK_PLAYER_STACK, NULL,
                                        CUBE_TASK_PLAYER_PRIO, &s_task, CUBE_TASK_PLAYER_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t send_cmd(uint8_t cmd, int32_t index)
{
    if (s_task == NULL || s_q == NULL) return ESP_ERR_INVALID_STATE;
    pl_qmsg_t m = { .cmd = cmd, .index = index };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t app_player_play(int32_t index)
{
    if (s_task == NULL) return ESP_ERR_INVALID_STATE;
    if (index < 0 || (uint32_t)index >= app_ncm_lib_count()) return ESP_ERR_INVALID_ARG;
    return send_cmd(PL_CMD_PLAY, index);
}

void app_player_toggle(void)
{
    (void)send_cmd(PL_CMD_TOGGLE, -1);
}

void app_player_next(void)
{
    (void)send_cmd(PL_CMD_NEXT, -1);
}

void app_player_prev(void)
{
    (void)send_cmd(PL_CMD_PREV, -1);
}

void app_player_stop(void)
{
    (void)send_cmd(PL_CMD_STOP, -1);
}

cube_player_state_t app_player_state(void)
{
    return (cube_player_state_t)s_snap.state;
}

int32_t app_player_index(void)
{
    return (s_snap.state == CUBE_PLAYER_IDLE) ? -1 : s_snap.index;
}

uint32_t app_player_position_ms(void)
{
    return (s_snap.state == CUBE_PLAYER_IDLE) ? 0 : position_ms();
}

unsigned app_player_stack_high_water(void)
{
    return s_stack_hw;
}

void app_player_debug(int cmd)
{
    if (cmd == APP_PLAYER_DEBUG_DROP) s_debug_drop = true;
}
