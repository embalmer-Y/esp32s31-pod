/*
 * app_player.c —— 播放器(DESIGN.md §5.4)
 *
 * 一个任务(栈在 PSRAM)做完全部:
 *   取地址(请 ncm 任务代取) → 连 CDN(GET; 续播带 Range) → 压缩数据进环形缓冲(PSRAM, 8MB)
 *   → 逐帧解 MP3(minimp3) → 重采样到 48k → 淡入淡出(按帧号乘增益) → 推混音器(AUDIO_SRC_NET 音源)
 * 读网络和解码在同一个循环里交替做: 混音器里的 PCM 有空位就解码, 环形缓冲有空位就读网络,
 * 都满了就等几毫秒 —— 下载节奏由 TCP 自己的流控跟着播放速度走, 所以不需要第二个任务。
 * 混音器的音源按"不可阻塞"配(它的阻塞等待中途停不下来), 这里自己看水位、放得下多少写多少。
 *
 * 当前歌还剩 5 秒时预取下一首(2026-11-29 用户定; 原来是放完了才去取下一首的地址):
 *   ① 请 ncm 任务取下一首的地址 —— 不等它, 这个循环照常解码, 每一圈来看一眼结果;
 *   ② 当前歌收完之后, 把下一首下到同一个环形缓冲里、接在当前歌后面(同一时刻只读一条连接);
 *   ③ 当前歌放完, 解码器直接接着解下一首: 不清缓冲、不重新预填充, 一首接一首没有间断。
 * 环形缓冲里的位置按"累计写入的第几个字节"记: 每首歌是一段, 读的时候不越过当前这一段的段尾,
 * 所以环里同时放着"当前歌的尾巴 + 下一首的开头"也不会串。预取的哪一步失败了就放弃它, 当前歌放完
 * 回到原来"取地址 → 连 CDN → 攒缓冲"的路。
 * 淡入淡出只有一套(2026-11-29 用户要求统一做): 都是基础库的"按位置走的斜坡"(cube_ramp_t) ——
 *   贴着音频走的在这里做(位置 = 帧在歌里的序号, 推给混音器之前乘上去): 每首歌出声淡入 0.3 秒;
 *   听感上还剩 3 秒时开始结尾淡出(增益按帧的序号算, 所以混音器里压着的那几秒也带着正确的衰减, 曲线连续);
 *   贴着时间走的在混音器里做(位置 = 拍号): 换歌 / 暂停 / 停止时让已经在响的声音淡出 0.15 秒再停(硬切会咔哒)。
 * (初版: 结尾淡出 5 秒、和预取同时触发, 换歌 / 暂停 / 停止都是立即停; 用户试听后改成现在这样。)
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
#include "pod_events.h"
#include "mp3dec.h"
#include "audio_mixer.h"
#include "app_ncm.h"

static const char *TAG = "player";

/* ---- 缓冲与节奏(都在 PSRAM; 数字见 docs/内存预算表.md) ---- */
#define PL_NET_RING_BYTES    (8u * 1024 * 1024)   /* 压缩数据环形缓冲: 320k 码率约 200 秒(用户定, 2026-11-29) */
#define PL_PCM_BUFFER_MS     3000                 /* 混音器里这首歌的 PCM(576KB) */
#define PL_PCM_PREFILL_MS    800                  /* 攒够这么久才开始出声 */
#define PL_PENDING_BYTES     (64u * 1024)         /* 解码前的线性缓冲(网络块尾部的半帧留在这里) */
#define PL_HTTP_CHUNK        16384
#define PL_CONNECT_TIMEOUT_MS 10000
#define PL_READ_TIMEOUT_MS   300                  /* 读数据的超时: 循环靠它保持可中止 */
#define PL_STALL_MS          15000                /* 这么久一个字节都没收到 → 按断线处理 */
#define PL_PREBUF_BYTES      80000                /* 起播前先攒够这么多压缩数据(320k 下约 2 秒) */
#define PL_PREBUF_WAIT_MS    2000                 /* ……但最多等这么久(网络慢时总得开始) */
#define PL_REARM_MS          5000                 /* 这段时间内第 2 次断粮: 重新按完整的预填充恢复 */
#define PL_ANCHORS_N         256                  /* 定位点: 约 7 秒(44.1k 一帧 26 毫秒) */
#define PL_URL_WAIT_MS       30000                /* 等取地址结果的上限 */
#define PL_OPEN_MAX          4                    /* 连 CDN 连不上, 最多试几次 */
#define PL_MIXER_FRAME_BYTES (48 * 10 * 2 * 2)    /* 混音器一拍(10ms)的字节数 */
#define PL_PCM_CAP_BYTES     ((size_t)PL_PCM_BUFFER_MS * 48 * 2 * 2)
#define PL_FRAME_MAX_FRAMES  1728                 /* 一帧 MP3 最多解出多少帧 48k(32k 码流 × 1.5) */
#define PL_RS_OUT_FRAMES     2048
/* 当前歌还剩这么久: 开始取下一首的地址并下载(用户定, 2026-11-29); 结尾淡出从听感上还剩 PL_FADE_MS 开始
 * 线性降到 0(用户试听后定 3 秒, 2026-11-29; 初值和预取一样是 5 秒) */
#define PL_NEXT_LEAD_MS      5000
#define PL_FADE_MS           3000
#define PL_FADEIN_MS         300                  /* 每首歌出声时淡入这么久 */
#define PL_FADEIN_FRAMES     ((uint64_t)CONFIG_ESP_POD_MIXER_RATE / 1000 * PL_FADEIN_MS)
#define PL_FADEOUT_FRAMES    ((uint64_t)CONFIG_ESP_POD_MIXER_RATE / 1000 * PL_FADE_MS)
/* 让声音停下来(换歌 / 暂停 / 停止): 正在响的音频已经在混音器里了, 由混音器淡出去再停
 * (用户 2026-11-29 定: 统一做淡入淡出; 时长我定) */
#define PL_STOP_FADE_MS      150
#define PL_FADE_TAIL_FRAMES  ((uint64_t)CONFIG_ESP_POD_MIXER_RATE / 1000 * 20)   /* 最后一帧收尾的斜坡 */
#define PL_FADE_FLOOR_Q15    655                  /* 淡出下限 2%(约 -34 dB): 数据没收完、结尾还没确定时留一点 */
#define PL_REC_LEAD_MS       5000                 /* 调试: 不预取的模式下自动录音从解码位置还剩这么久开始(和淡出同一个起点: 听感上还剩 8 秒, 录 10 秒正好盖住结尾) */
#define PL_UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) " \
               "Chrome/124.0.0.0 Safari/537.36"
#define PL_RATE              CONFIG_ESP_POD_MIXER_RATE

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

/* 一首歌在环形缓冲里占的一段: 正在播的这首(s_cur), 和预取的下一首(s_pf.seg) */
typedef struct {
    int32_t  index;          /* 歌单里的序号 */
    uint64_t song_id;
    ncm_song_url_t url;
    int64_t  url_at;         /* 取到地址的时刻 */
    uint32_t duration_ms;
    bool     trial;          /* 服务器只给试听片段 */
    bool     eof;            /* 网络这边收完了 */
    uint32_t rx;             /* 这一段一共收了多少字节 */
    uint64_t start_abs;      /* 这一段的起点在"累计写入"里的位置(见 s_st.rd_abs) */
    int64_t  last_data;      /* 上一次收到数据的时刻 */
    esp_http_client_handle_t http;   /* 这一段的连接; NULL = 没开着 */
    unsigned opens;          /* 连接打不开, 试了几次 */
    int64_t  retry_at;       /* 到这个时刻才再试打开 */
} pl_seg_t;

/* 预取的下一首走到哪一步了 */
typedef enum { PF_OFF = 0, PF_ASKING, PF_ARMED, PF_LOADING, PF_DONE } pl_pf_t;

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
    uint8_t   *grab;                   /* 排障: 最近开始下载的那一首先收到的压缩数据(APP_PLAYER_GRAB_BYTES) */
    size_t     grab_len;
    bool       rs_mono;
    player_anchor_t *anchors;            /* PL_ANCHORS_N 个, PSRAM(见 bufs_ready) */
    player_anchors_t an;
    /* 环形缓冲里的位置: "累计写入" = 环清空以来一共写进去多少字节(只增不减), "累计读出" = rd_abs。
     * 环里现存的是 [累计读出, 累计写入), 累计写入 = rd_abs + 环里的字节数 */
    uint64_t   rd_abs;
    uint64_t   dec_bytes;              /* 解码器一共吃掉的字节 = 现在在文件的第几个字节 */
    uint64_t   cum_frames;             /* 这一首一共推给混音器的帧数(换歌归零) */
    uint64_t   first_frame;            /* 这一首第一个解出来的帧在文件的第几个字节; PLAYER_NO_POS = 还没有 */
    int64_t    rem_dec_ms;             /* 最近一次估计: 解码位置离这一首的结尾还剩多久(-1 = 算不出来) */
    uint64_t   song_end_frame;         /* 由它换算的"这一首的结尾在第几帧"(0 = 没有估计); 淡出按帧号算, 见 player_logic.h */
    bool       playing_sent;           /* 这一首"第一块 PCM 进了混音器"的事件发过了(每首发一次) */
    uint32_t   bad_frames;             /* 解不出来的帧(诊断) */
    uint8_t    bad_pos_n;              /* bad_pos 里记了几处 */
    uint64_t   bad_pos[8];             /* 前 8 处认不出的帧在文件里的位置(诊断) */
    /* 排障: 前 12 次"认不出的帧"的现场(类型见 app_player.h) */
    app_player_bad_evt_t ev[APP_PLAYER_BAD_EVT_MAX];
    uint8_t    ev_n;
    uint32_t   reads;                  /* 排障: 这一首先做了几次网络读取; 最短 / 最长一次读了多少 */
    uint32_t   read_min, read_max;
    uint32_t   read_ms_max;             /* 最久的一次读取用了多少毫秒 */
    uint32_t   dec_us, dec_n;           /* 排障: 解码累计耗时 / 帧数 */
    uint32_t   read_us;                 /* 排障: 读网络累计耗时 */
    uint32_t   rs_us;                   /* 排障: 重采样 + 写混音器累计耗时 */
    int64_t    t_start;                 /* 这一首先开始收数据的时刻 */
    int32_t    rate_hz;                /* 码流采样率(诊断) */
    /* 起播前的预缓冲 / 断粮后的恢复(2026-11-28 板上实测: 开发环境的网络时快时慢, 只靠混音器
     * 0.8 秒的预填充, 网络一慢就开始反复卡顿) */
    bool       prebuf;                  /* true = 还在攒数据, 暂不解码 */
    int64_t    t_first_byte;            /* 这一首先收到数据的时间(也是预缓冲的计时起点) */
    uint32_t   underruns_seen;          /* 上次看的时候混音器的断粮计数 */
    int64_t    t_underrun;              /* 上一次断粮的时间(0 = 还没有过) */
} s_st;

static pl_seg_t s_cur;                  /* 正在播的这一首(只有播放器任务改) */
static struct {
    pl_seg_t  seg;
    uint8_t   state;                    /* pl_pf_t */
    unsigned  attempt;                  /* 取地址试到第几次 */
    int64_t   asked_at;                 /* 发出取地址请求的时刻 */
    int64_t   retry_at;                 /* 取地址失败后, 到这个时刻再试 */
    int64_t   t_begin;                  /* 开始预取的时刻 */
    unsigned  skips;                    /* 为了找到这一首, 中间跳过了几首播不了的 */
    bool      touched;                  /* 这一次播放里预取有没有盯上一首歌(后来放手了也算) */
} s_pf;
static unsigned s_skips;                /* 连着跳过了几首播不了的 */
static uint32_t s_drain_underruns;      /* 放完一首时混音器必然记的那一次欠载(尾音不足一拍): 不算卡顿, 诊断里扣掉 */
static player_fade_t s_fade;          /* 这一首的淡入 / 淡出(位置 = 这一首的输出帧号, 见 player_logic.h) */

static bool     s_want_pause;          /* 播放中收到"暂停": 下一圈循环就办 */
static bool     s_paused;
static uint64_t s_resume_from;         /* 续播要用的文件字节位置 */
static uint64_t s_resume_frames;
static volatile bool s_debug_drop;     /* 调试: 下一圈循环假装断线(验证续播路径) */
static volatile bool s_debug_nopredict; /* 调试: 假装算不出还剩多久(验证没有预取 / 长淡出的那条路) */
static volatile bool s_debug_rec;      /* 调试: 淡出开始时自动录 10 秒混音器的输出 */
static bool     s_rec_done;           /* 调试: 这一首已经自动录过了(每首只录一次) */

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
                            .index = s_cur.index, .duration_ms = s_cur.duration_ms };
    taskENTER_CRITICAL(&s_snap_mux);
    s_snap.state = (uint8_t)st;
    s_snap.index = s_cur.index;
    s_snap.duration_ms = s_cur.duration_ms;
    taskEXIT_CRITICAL(&s_snap_mux);
    static const char *const toast_word[] = { "", " (toast: 跳过)", " (toast: 网络)", " (toast: 都播不了)",
                                              " (toast: 试听)" };
    ESP_LOGI(TAG, "state: %s%s (#%" PRId32 ")", state_word(st),
             (unsigned)toast < 5 ? toast_word[toast] : "", s_cur.index);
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

/* 让声音停下来 —— 换歌 / 暂停 / 停止都先走这里: 正在响的音频已经在混音器里了, 由混音器按拍号把它淡出去
 * (同一条 cube_ramp; 硬切会咔哒), 等够时间再停。没在出声(暂停中、还没攒够预填充)就不等 */
static void fade_out_playing(void)
{
    if (!s_snap.active) return;
    ESP_LOGI(TAG, "fade: %d 毫秒淡出后停声", PL_STOP_FADE_MS);
    audio_mixer_source_fade_out(s_src, PL_STOP_FADE_MS);
    vTaskDelay(pdMS_TO_TICKS(PL_STOP_FADE_MS + 30));
}

static void source_off_faded(void)
{
    fade_out_playing();
    source_off();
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
    return (uint32_t)(played_frames() * 1000ULL / PL_RATE);
}

/* 暂停: 声音淡出去, 记下那时的位置(淡出的这 0.15 秒里还在往前播), 再停
 * (停了之后缓冲被清掉, 就算不出来了) */
static void source_off_paused(void)
{
    fade_out_playing();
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

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

/* ==================== 缓冲 ==================== */

/* 全部就绪才返回 true(第一次播放时分配, 之后常驻) */
static bool bufs_ready(void)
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
    return cube_psram_static((void **)&s_st.grab, APP_PLAYER_GRAB_BYTES) != NULL &&
           cube_psram_static((void **)&s_st.anchors, sizeof(player_anchor_t) * PL_ANCHORS_N) != NULL &&
           cube_psram_static((void **)&s_st.chunk, PL_HTTP_CHUNK) != NULL &&
           cube_psram_static((void **)&s_st.pending, PL_PENDING_BYTES) != NULL &&
           cube_psram_static((void **)&s_st.pcm, 1152 * 2 * sizeof(int16_t)) != NULL &&
           cube_psram_static((void **)&s_st.rs_out, PL_RS_OUT_FRAMES * 2 * sizeof(int16_t)) != NULL;
}

/* 累计写入 = 累计读出 + 环里现存的 */
static uint64_t wr_abs(void)
{
    return s_st.rd_abs + (uint64_t)cube_ringbuf_available(s_st.ring);
}

/* 正在播的这一首在环里还没读出来的字节(环里可能还有预取的下一首, 不算) */
static size_t cur_in_ring(void)
{
    uint64_t end = s_cur.start_abs + s_cur.rx;
    return (end > s_st.rd_abs) ? (size_t)(end - s_st.rd_abs) : 0;
}

/* 换一首歌: 解码器、重采样器、定位点、统计、淡出全部归零(环和淡入的帧号不动) */
static void song_state_reset(void)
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
static bool stream_reset(void)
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
static void stream_seek(uint64_t byte_pos, uint64_t frames)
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
static void seg_start(pl_seg_t *s, int32_t index, const ncm_song_info_t *info, const ncm_song_url_t *u,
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

static void seg_close(pl_seg_t *s)
{
    if (s->http != NULL) {
        esp_http_client_cleanup(s->http);
        s->http = NULL;
    }
}

static const char *pf_word(unsigned st)
{
    static const char *const w[] = { "没有", "取地址", "地址到手", "下载中", "收完" };
    return (st < 5) ? w[st] : "?";
}

/* ==================== 解码 ==================== */

/* MPEG Layer III 一帧多长(字节), 从帧头算; 和 minimp3 用的是同一个公式。0 = 不是合法的 Layer III 帧头 */
static int mp3_frame_length(const uint8_t *h)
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

/* 解一帧 → 重采样 → 淡入淡出 → 推混音器。
 * *consumed = 这次吃掉的字节(帧前被当成垃圾跳过的也算, 文件位置才对得上); 0 = 数据不够, 什么都没动。
 * last: 这是这一首的最后一帧(结尾收一个短斜坡)。返回是否解出了声音 */
static bool decode_one(size_t *consumed, bool last)
{
    *consumed = 0;
    const uint8_t *start_p = s_st.pending;
    const int left_orig = (int)s_st.pending_len;
    uint64_t pos_before = s_st.dec_bytes;
    uint64_t frames_before = s_st.cum_frames;
    int reserv_before = MP3DebugReserv(s_st.dec);

    uint8_t *rp = (uint8_t *)start_p;           /* 垫片的接口不是 const 的(它只前移指针) */
    int left = left_orig;
    int64_t td0 = esp_timer_get_time();
    int rc = MP3Decode(s_st.dec, &rp, &left, s_st.pcm, 0);
    s_st.dec_us += (uint32_t)(esp_timer_get_time() - td0);
    s_st.dec_n++;
    size_t used = (size_t)(rp - start_p);
    if (used == 0) return false;                 /* 数据不够(或连帧头都还没看全): 等更多数据 */
    *consumed = used;
    s_st.dec_bytes = pos_before + used;

    if (rc != ERR_MP3_NONE) {
        /* 整段被跳过(帧前的垃圾), 或者这一帧解不出来(比特池对不上等) */
        s_st.bad_frames++;
        if (s_st.bad_pos_n < sizeof(s_st.bad_pos) / sizeof(s_st.bad_pos[0])) {
            s_st.bad_pos[s_st.bad_pos_n++] = pos_before;
        }
        if (s_st.ev_n < APP_PLAYER_BAD_EVT_MAX) {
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
        return false;
    }

    MP3FrameInfo fi;
    MP3GetLastFrameInfo(s_st.dec, &fi);
    int ch = (fi.nChans == 1 || fi.nChans == 2) ? fi.nChans : 2;
    if (fi.outputSamps <= 0 || fi.samprate <= 0) return false;
    size_t in_frames = (size_t)fi.outputSamps / (size_t)ch;

    if (s_st.rs_rate != fi.samprate || s_st.rs_mono != (ch == 1)) {
        cube_resampler_init(&s_st.rs, (float)fi.samprate, (float)PL_RATE);
        s_st.rs_rate = fi.samprate;
        s_st.rs_mono = (ch == 1);
        s_st.rate_hz = fi.samprate;
        if (s_st.cum_frames == 0) {
            ESP_LOGI(TAG, "stream: %d Hz %d ch, %d kbps%s", fi.samprate, ch, fi.bitrateKbps,
                     fi.samprate == PL_RATE ? "" : " (linear-interp resampled)");
        }
    }
    size_t n = s_st.rs_mono
                   ? cube_resampler_process_mono_to_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                           PL_RS_OUT_FRAMES)
                   : cube_resampler_process_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                   PL_RS_OUT_FRAMES);
    if (n == 0) return false;
    if (n > PL_RS_OUT_FRAMES) n = PL_RS_OUT_FRAMES;

    if (s_st.first_frame == PLAYER_NO_POS) s_st.first_frame = pos_before;

    /* 增益 = 淡入 × 淡出(player_fade_gains), 位置是这一帧在歌里的序号 —— 不按写入的时刻: 一圈循环里可能
     * 一口气解几十帧, 它们播出的时候各不相同。在这一帧之内是一条斜坡(前后两帧首尾相接, 没有台阶) */
    int32_t g0, g1;
    player_fade_gains(&s_fade, frames_before, n, &g0, &g1);
    cube_pcm_ramp_gain(s_st.rs_out, n, g0, g1);
    if (last && n > 0) {
        size_t tail = (n < PL_FADE_TAIL_FRAMES) ? n : (size_t)PL_FADE_TAIL_FRAMES;
        cube_pcm_ramp_gain(s_st.rs_out + (n - tail) * 2, tail, g1, 0);   /* 最后一帧: 收一个短尾巴 */
    }

    player_anchors_push(&s_st.an, frames_before, pos_before);
    set_cum_frames(frames_before + n);
    int64_t tr0 = esp_timer_get_time();
    size_t bytes = n * 2 * sizeof(int16_t);
    size_t got = audio_mixer_source_write(s_src, s_st.rs_out, bytes, 0);
    s_st.rs_us += (uint32_t)(esp_timer_get_time() - tr0);
    if (got != bytes) {
        ESP_LOGW(TAG, "pcm: mixer had no room (%u of %u bytes dropped)", (unsigned)(bytes - got),
                 (unsigned)bytes);
    }
    if (!s_st.playing_sent) {
        /* 第一块 PCM 进了混音器: 告诉外界"播放中"(混音器还要攒够预填充才真的出声) */
        s_st.playing_sent = true;
        if (s_snap.state == CUBE_PLAYER_LOADING) publish(CUBE_PLAYER_PLAYING, CUBE_PLAYER_TOAST_NONE);
    }
    return true;
}

/* 把环形缓冲里属于当前这一首的数据尽量解码, 直到混音器快满。返回是否解出了东西。
 * *seg_done: 这一首的数据到这儿都解完了(网络收完, 环里和 pending 里都不剩) */
static bool decode_some(bool *seg_done)
{
    bool any = false;
    *seg_done = false;
    bool eof = s_cur.eof;                       /* 这一首网络收完了: 之后解完这些就没有了 */
    if (s_st.prebuf) {
        /* 起播前先攒一会儿: 网络快时 2 秒的音频 0.3 秒就到了, 几乎不拖慢起播; 网络慢时最多等 2 秒
         * (从收到第一个字节起算 —— 在那之前 t_first_byte 是 0, 不能拿来算"等了多久") */
        if (!eof && s_st.t_first_byte == 0) return false;
        size_t have = s_st.pending_len + cur_in_ring();
        int64_t waited_ms = (now_us() - s_st.t_first_byte) / 1000;
        if (!eof && have < PL_PREBUF_BYTES && waited_ms < PL_PREBUF_WAIT_MS) return false;
        s_st.prebuf = false;
    }
    for (;;) {
        size_t free = pcm_free();
        if (free < PL_FRAME_MAX_FRAMES * 4) break;
        if (!eof && free < PL_FRAME_MAX_FRAMES * 4 + 1024) break;
        /* pending 里的数据先补足 —— 只拿当前这一首的, 不越过段尾(段尾后面是预取的下一首) */
        if (s_st.pending_len < PL_PENDING_BYTES) {
            size_t can = cur_in_ring();
            if (can > PL_PENDING_BYTES - s_st.pending_len) can = PL_PENDING_BYTES - s_st.pending_len;
            if (can > 0) {
                size_t got = cube_ringbuf_read(s_st.ring, s_st.pending + s_st.pending_len, can);
                s_st.pending_len += got;
                s_st.rd_abs += got;
            }
        }
        if (s_st.pending_len < 4) break;

        /* minimp3 的脾气(它的 mp3dec_decode_frame, 2026-11-28 读源码 + 板上实测确认): 交进去的这一帧
         * 后面必须跟着下一帧的帧头(4 个字节), 否则它认为失步, 把整个解码器状态清零重同步 —— 比特池、
         * 滤波器组的重叠历史全丢: 那一帧从静音淡入, 后面靠比特池的帧整帧丢掉。网络一块一块地来, 缓冲
         * 见底时最后那半帧正好会触发它(实测每 16384 字节的读取边界一次, 听感是持续的杂音)。
         * 所以帧头合法时, 要等"整帧 + 下一帧帧头"都到齐再交给它。 */
        int left = (int)s_st.pending_len;
        int flen = mp3_frame_length(s_st.pending);
        bool last = false;
        if (flen > 0 && left < flen + 4) {
            if (!(eof && left >= flen)) break;  /* 还没到齐: 等 */
            /* 这一首到此为止: 把这一帧自己的帧头接在后面凑数, 让解码器照常走快路径 */
            if (left + 4 <= (int)PL_PENDING_BYTES) {
                memcpy(s_st.pending + left, s_st.pending, 4);
                s_st.pending_len = (size_t)left + 4;
            }
            last = true;
        }
        /* 帧头不合法(flen == 0, 比如 ID3 标签): 也交给它, 由它自己找下一帧(它找得准)。
         * 不在这里自己扫同步字: 宽松的同步字判断会把数据里一串 0xFF 当成帧头, 把前面的数据整段丢掉 */
        size_t consumed = 0;
        if (decode_one(&consumed, last)) any = true;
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
    }
    if (s_cur.eof && cur_in_ring() == 0) {
        if (s_st.pending_len == 0) {
            *seg_done = true;                            /* 都解完了 */
        } else if (!any && pcm_free() >= PL_FRAME_MAX_FRAMES * 4) {
            *seg_done = true;                            /* 尾巴上只剩半帧 / 垃圾: 丢掉 */
        }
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
        *next_index = player_next_index(s_cur.index, lib_count());
        return (*next_index < 0) ? PLACT_STOP : PLACT_SWITCH;
    case PL_CMD_PREV: {
        uint64_t f = s_paused ? s_snap.paused_frames : played_frames();
        uint32_t pos = (uint32_t)(f * 1000ULL / PL_RATE);
        *next_index = player_prev_index(s_cur.index, lib_count(), pos);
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
                     (s_snap.paused_frames * 1000ULL / PL_RATE), a.byte_pos);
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
    uint32_t underruns_before = audio_mixer_source_underruns(s_src);
    int64_t deadline = now_us() + (int64_t)(PL_PCM_BUFFER_MS + 1000) * 1000;
    for (;;) {
        pl_act_t a = poll_cmd(next_index);
        if (a != PLACT_NONE) return a;
        s_want_pause = false;                       /* 都放完了才来的"暂停": 不理 */
        if (audio_mixer_source_buffered(s_src) < PL_MIXER_FRAME_BYTES) break;
        if (now_us() > deadline) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    /* 最后不足一拍的那点混音器读不满, 会记一次欠载 —— 这是每首歌收尾都有的, 不是卡顿 */
    s_drain_underruns += audio_mixer_source_underruns(s_src) - underruns_before;
    return PLACT_NONE;
}

/* ==================== 取地址 ==================== */

enum { PLURL_OK = 0, PLURL_FAIL = -1, PLURL_ACTED = 1 };

/* 丢掉取地址结果队列里排着的旧结果(预取时发的请求, 结果回来时已经没人等了) */
static void url_results_flush(void)
{
    ncm_url_result_t stale;
    while (app_ncm_url_result(&stale, 0)) {
        ESP_LOGI(TAG, "url: dropped a stale result for song %" PRIu64, stale.song_id);
    }
}

/* 请 ncm 任务取一首歌的地址, 等结果(最多重试 PLAYER_MAX_RETRY 次) */
static int get_url(uint64_t song_id, ncm_url_result_t *r, pl_act_t *act, int32_t *next_index)
{
    url_results_flush();
    for (unsigned attempt = 1; attempt <= PLAYER_MAX_RETRY; attempt++) {
        if (app_ncm_request_url(song_id) != ESP_OK) return PLURL_FAIL;
        int64_t deadline = now_us() + (int64_t)PL_URL_WAIT_MS * 1000;
        for (;;) {
            *act = poll_cmd(next_index);
            if (*act != PLACT_NONE) return PLURL_ACTED;
            if (now_us() > deadline) break;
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

/* ==================== 预取下一首 ==================== */

/* 不要预取了(用户切歌 / 暂停 / 断线重连 / 预取自己失败): 关掉它的连接, 回到 OFF。
 * 盯的是哪一首、跳过了几首留着给主循环用(它接着从那一首往下播, 不重复置灰、重复提示)。
 * 环里已经收下的下一首数据不用管: 走到这里的路随后都会清环(回到主循环重新开始 / 续播重新下载) */
static void prefetch_drop(void)
{
    seg_close(&s_pf.seg);
    if (s_pf.state != PF_OFF) {
        ESP_LOGI(TAG, "prefetch: 放弃(刚才在: %s)", pf_word(s_pf.state));
    }
    s_pf.state = PF_OFF;
}

/* 取地址的结果到了: 播不了就置灰、提示, 再往后找一首 */
static void prefetch_not_playable(const ncm_song_url_t *u)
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

static void prefetch_begin(void)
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
static void prefetch_open(void)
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
static void prefetch_tick(void)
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
        if (app_ncm_url_result(&r, 0)) {
            if (r.song_id != s_pf.seg.song_id) break;       /* 别的请求迟到的结果: 丢掉, 留给下一个取的人 */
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
static void adopt_prefetch(void)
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

enum { PLW_IDLE = 0, PLW_DATA = 1, PLW_STALL = 2 };

/* 读一段连接的数据进环形缓冲。同一时刻只读一条: 当前歌的连接开着就读它, 否则读预取的;
 * 两条都没开、当前歌又收完了, 该轮到预取的那首(去连它)。
 * 返回 PLW_DATA = 写进去数据 / 收完了; PLW_STALL = 当前歌这条连接停滞了(要重连) */
static int writer_step(void)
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
    s_st.read_us += (uint32_t)(now_us() - tr);
    s_st.reads++;
    {
        uint32_t ms = (uint32_t)((now_us() - tr) / 1000);
        if (ms > s_st.read_ms_max) s_st.read_ms_max = ms;
    }
    if (n > 0) {
        if (s->rx == 0) s->start_abs = wr_abs();          /* 这一段从环里现在的末尾开始 */
        (void)cube_ringbuf_write(s_st.ring, s_st.chunk, (size_t)n);
        s->rx += (uint32_t)n;
        s->last_data = now_us();
        if (s_st.read_min == 0 || (uint32_t)n < s_st.read_min) s_st.read_min = (uint32_t)n;
        if ((uint32_t)n > s_st.read_max) s_st.read_max = (uint32_t)n;
        if (s_st.grab != NULL && s->rx <= APP_PLAYER_GRAB_BYTES) {
            /* 排障: 最近开始下载的那一首, 开头留一份 */
            size_t at = s->rx - (uint32_t)n;
            size_t take = APP_PLAYER_GRAB_BYTES - at;
            if ((size_t)n < take) take = (size_t)n;
            if (at == 0) s_st.grab_len = 0;
            memcpy(s_st.grab + at, s_st.chunk, take);
            s_st.grab_len = at + take;
        }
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

/* ==================== 播放 ==================== */

enum { PLR_DONE = 0, PLR_ACTED = 1, PLR_STALLED = 2, PLR_PAUSED = 3 };

/* 估计当前歌还剩多久; 该淡出就开始(解码位置进了最后 PL_FADE_MS: 这时写下去的帧播出时正好听感上还剩
 * PL_FADE_MS —— 前提是混音器里压着满满的 3 秒; 水位低的话淡出会晚一点开始、短一点, 不会提前)。
 * s_st.rem_dec_ms 永远是真实的估计; "假装算不出"的调试开关只拦住下面的决定 */
static void progress_update(void)
{
    player_progress_t p = {
        .file_size = s_cur.url.size,
        .first_frame = s_st.first_frame,
        .dec_bytes = s_st.dec_bytes,
        .out_frames = s_st.cum_frames,
        .duration_ms = s_cur.duration_ms,
    };
    s_st.rem_dec_ms = player_remaining_ms(&p, (uint32_t)PL_RATE);
    s_st.song_end_frame = player_song_end_frame(s_st.cum_frames, s_st.rem_dec_ms, (uint32_t)PL_RATE);
    if (s_debug_nopredict) {
        /* 不预取的模式: 没有淡出可录, 还剩 PL_REC_LEAD_MS 时录 10 秒, 拿来当"没淡出"的参考 */
        if (s_debug_rec && !s_rec_done && player_in_lead_window(s_st.rem_dec_ms, PL_REC_LEAD_MS)) {
            s_rec_done = true;
            ESP_LOGI(TAG, "fade: 不预取的模式, 还剩 %" PRId64 " ms: 自动录音(参考)", s_st.rem_dec_ms);
            (void)audio_mixer_debug_record(10);
        }
        return;
    }
    if (!player_in_lead_window(s_st.rem_dec_ms, PL_FADE_MS)) return;
    /* 斜坡铺在估计出来的结尾前 PL_FADEOUT_FRAMES 帧上, 每一圈按最新的估计挪; 数据没收完时下限 2%,
     * 收完了(结尾确定了)才降到 0 */
    bool first = !s_fade.out_on && s_st.song_end_frame >= PL_FADEOUT_FRAMES;
    player_fade_out(&s_fade, s_st.song_end_frame, PL_FADEOUT_FRAMES, s_cur.eof ? 0 : PL_FADE_FLOOR_Q15);
    if (!first) return;
    ESP_LOGI(TAG, "fade: 开始淡出(估计还剩 %" PRId64 " ms, %d ms 降到 0)", s_st.rem_dec_ms, PL_FADE_MS);
    if (s_debug_rec && !s_rec_done) {
        s_rec_done = true;
        esp_err_t err = audio_mixer_debug_record(10);
        ESP_LOGI(TAG, "fade: 自动录音 %s", esp_err_to_name(err));
    }
}

/* 主循环, 直到当前这首放完 / 收到命令 / 断线。放完: 接上了预取的下一首就在里面接着播 */
static int pump(pl_act_t *act, int32_t *next_index)
{
    static int64_t last_log;
    last_log = 0;
    for (;;) {
        *act = poll_cmd(next_index);
        if (*act != PLACT_NONE) return PLR_ACTED;
        if (s_want_pause) return PLR_PAUSED;
        if (s_debug_drop) {
            s_debug_drop = false;
            ESP_LOGW(TAG, "cdn: (debug) simulated drop");
            return PLR_STALLED;
        }

        /* 断粮反复出现: 混音器欠载后只攒 1/4 预填充(200ms)就恢复, 网络慢时变成每隔一两秒卡一下。
         * PL_REARM_MS 内第 2 次断粮 → 把音源关一下再开, 让它按完整的 800ms 预填充重新起步 */
        {
            uint32_t u = audio_mixer_source_underruns(s_src);
            if (u != s_st.underruns_seen) {
                int64_t now = now_us();
                if (s_st.t_underrun != 0 && now - s_st.t_underrun < (int64_t)PL_REARM_MS * 1000) {
                    ESP_LOGW(TAG, "starved again within %d ms: re-arming full prefill", PL_REARM_MS);
                    audio_mixer_set_source_active(s_src, false);
                    audio_mixer_set_source_active(s_src, true);
                }
                s_st.t_underrun = now;
                s_st.underruns_seen = u;
            }
        }

        progress_update();
        prefetch_tick();

        bool seg_done = false;
        bool progressed = decode_some(&seg_done);
        if (seg_done) {
            if (s_pf.state == PF_LOADING || s_pf.state == PF_DONE) {
                adopt_prefetch();                     /* 不间断, 接着播下一首 */
                continue;
            }
            prefetch_drop();
            return PLR_DONE;
        }

        int w = writer_step();
        if (w == PLW_STALL) {
            ESP_LOGW(TAG, "cdn: no data for %d ms", PL_STALL_MS);
            return PLR_STALLED;
        }
        if (w == PLW_DATA) progressed = true;

        /* 排障: 每 2 秒一行缓冲水位(网络环 / pending / 混音器里的 PCM)和读取情况 */
        {
            int64_t now = now_us();
            if (last_log == 0) last_log = now;
            if (now - last_log >= 2000000) {
                last_log = now;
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
        }
        if (!progressed) vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* 播 s_cur 这一首(地址已经在手)。返回 0 = 放完了; 1 = 收到了换歌 / 停止的命令(*act / *next_index);
 * -1 = 网络不行, 放弃。放完时如果中途接上了预取的下一首, s_cur 就是最后播的那一首 */
/* 收到了换歌 / 停止的命令: 声音淡出去, 回主循环(没在出声就不等) */
static int stream_acted(void)
{
    source_off_faded();
    return 1;
}

/* 网络不行, 这一首放不下去了: 立即停(数据已经断了十几秒, 早就没声音了), 回主循环报错 */
static int stream_failed(void)
{
    source_off();
    return -1;
}

static int play_stream(pl_act_t *act, int32_t *next_index)
{
    if (!stream_reset()) {
        ESP_LOGE(TAG, "decoder init failed");
        return stream_failed();
    }
    uint64_t from = 0;
    unsigned stalls = 0;
    for (;;) {
        /* 地址要过期了(暂停久了 / 断了一会儿): 重新取 */
        if (player_url_stale(s_cur.url.expi_s, (uint32_t)((now_us() - s_cur.url_at) / 1000000))) {
            ncm_url_result_t r;
            ESP_LOGI(TAG, "url: stale, refreshing");
            int rc = get_url(s_cur.song_id, &r, act, next_index);
            if (rc == PLURL_ACTED) return stream_acted();
            if (rc == PLURL_FAIL || !player_url_usable(&r.url)) return stream_failed();
            s_cur.url = r.url;
            s_cur.url_at = now_us();
        }
        int status = 0;
        s_cur.http = http_open(s_cur.url.url, from, &status);
        if (s_cur.http == NULL) {
            if ((status == 403 || status == 404) && from > 0) {   /* 地址失效: 续播时才换新的重试 */
                s_cur.url_at = 0;
                continue;
            }
            if (++s_cur.opens > PL_OPEN_MAX) return stream_failed();
            *act = wait_cmd(player_retry_wait_ms(s_cur.opens), next_index);
            if (*act != PLACT_NONE) return stream_acted();
            continue;
        }
        s_cur.last_data = now_us();
        source_on();
        if (s_snap.state == CUBE_PLAYER_PAUSED) publish(CUBE_PLAYER_PLAYING, CUBE_PLAYER_TOAST_NONE);
        int rc = pump(act, next_index);
        if (rc != PLR_DONE) {
            prefetch_drop();                       /* 不接着播了: 预取的连接不要了 */
            seg_close(&s_cur);
        }
        switch (rc) {
        case PLR_DONE:
            ESP_LOGI(TAG, "song done: #%" PRId32 " %" PRIu64 " ms, rx %u bytes, bad frames %u, stack free %u",
                     s_cur.index, s_st.cum_frames * 1000ULL / PL_RATE, (unsigned)s_cur.rx,
                     (unsigned)s_st.bad_frames, (unsigned)uxTaskGetStackHighWaterMark(NULL));
            *act = drain(next_index);
            if (*act == PLACT_NONE) {
                source_off();                       /* 自然放完 */
                return 0;
            }
            return stream_acted();                  /* 尾音还没放完就来了换歌 / 停止 */
        case PLR_ACTED:
            return stream_acted();                  /* 换歌 / 停止: 都是淡出去 */
        case PLR_PAUSED:
            *act = do_pause(next_index);            /* 暂停时声音已经淡出停掉了 */
            if (*act != PLACT_NONE) return stream_acted();
            from = s_resume_from;                            /* 续播: 从暂停那一刻在播的那一帧重新连 */
            stream_seek(from, s_resume_frames);
            stalls = 0;
            continue;
        case PLR_STALLED:
        default:
            /* 断线: 手里已经收到的数据(pending + 环形缓冲里属于这一首的, 从解码器现在的位置起连续)接着用,
             * 只从它们之后接着下 */
            if (++stalls > PLAYER_MAX_RETRY) return stream_failed();
            from = s_st.dec_bytes + s_st.pending_len + cur_in_ring();
            if (s_cur.url.size > 0 && from >= s_cur.url.size) {            /* 整个文件都到手了: 当作放完 */
                ESP_LOGI(TAG, "cdn: stalled at end of file, treating as done");
                *act = drain(next_index);
                if (*act == PLACT_NONE) {
                    source_off();
                    return 0;
                }
                return stream_acted();
            }
            ESP_LOGW(TAG, "cdn: resuming at byte %" PRIu64 " (have %u beyond decoder)", from,
                     (unsigned)(from - s_st.dec_bytes));
            *act = wait_cmd(player_retry_wait_ms(stalls), next_index);
            if (*act != PLACT_NONE) return stream_acted();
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

    s_skips = 0;
    int32_t cur = index;
    int32_t next_index = -1;
    pl_act_t act = PLACT_NONE;
    while (app_ncm_lib_state() == CUBE_LIB_READY || app_ncm_lib_state() == CUBE_LIB_LOADING) {
        if ((uint32_t)cur >= lib_count()) break;
        const ncm_song_info_t *info = app_ncm_lib_song((size_t)cur);
        if (info == NULL) break;
        s_want_pause = false;
        s_paused = false;
        seg_start(&s_cur, cur, info, NULL, 0);
        memset(&s_pf, 0, sizeof(s_pf));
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
            app_ncm_lib_mark_unplayable((size_t)cur);
            s_skips++;
            ESP_LOGW(TAG, "#%" PRId32 " not playable: code %d, type %s", cur, r.url.code, r.url.type);
            if (player_skip_limit_reached(s_skips)) {
                publish(CUBE_PLAYER_IDLE, CUBE_PLAYER_TOAST_ALL_SKIP);
                return;
            }
            publish(CUBE_PLAYER_LOADING, CUBE_PLAYER_TOAST_SKIP);
            cur = player_next_index(cur, lib_count());
            continue;
        }
        s_skips = 0;
        int64_t url_at = now_us();
        s_cur.url = r.url;
        s_cur.url_at = url_at;
        s_cur.trial = r.url.trial;
        if (r.url.trial) publish(CUBE_PLAYER_LOADING, CUBE_PLAYER_TOAST_TRIAL);

        rc = play_stream(&act, &next_index);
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
        /* 放完了: 预取盯过一首就从它往下播(为了找到它跳过的那几首已经置灰、提示过, 不重复) */
        if (s_pf.touched) {
            cur = s_pf.seg.index;
            s_skips = s_pf.skips;
        } else {
            cur = player_next_index(s_cur.index, lib_count());
            s_skips = 0;                           /* 这一首播成了: 连着跳过的链条断在这儿 */
        }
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

uint32_t app_player_duration_ms(void)
{
    return (s_snap.state == CUBE_PLAYER_IDLE) ? 0 : s_snap.duration_ms;
}

unsigned app_player_stack_high_water(void)
{
    return s_stack_hw;
}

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
