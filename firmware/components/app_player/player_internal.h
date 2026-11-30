/*
 * player_internal.h —— 播放器组件的内部约定(私有: 只在 app_player 内用; 2026-11-29 架构重构批次 D 拆出)
 *
 * 播放器还是一个任务、一个状态机(DESIGN.md §5.4 的说明在 app_player.c 的文件头)。拆开之前这些都在
 * 一个 1549 行的 app_player.c 里; 现在按"谁管哪一段"分文件, **所有函数仍然只在播放器任务里跑**,
 * 变量的名字、归属和并发语义都没变(别的任务只读 s_snap、只投 s_q、只写三个调试开关):
 *   app_player.c       任务、命令、主循环(pump)、一首歌的流程(play_stream / play_from)、对外接口
 *   player_stream.c    网络这一边: 环形缓冲与"每首歌一段"、连 CDN、读数据、取地址、预取下一首
 *   player_decode.c    解码这一边: 一帧 → 重采样 → 淡入淡出 → 推混音器; 还剩多久的估计
 *   player_diag.c      诊断统计与排障开关(别的任务经 app_player_diag / _bad_events / _grab_* 来读)
 *   player_logic.c     纯判定(公开头 player_logic.h, 宿主可测)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_client.h"        /* esp_http_client_handle_t */

#include "cubecore.h"             /* 环形缓冲、重采样、PCM 斜坡 */
#include "ncm_library.h"         /* ncm_song_url_t、ncm_url_result_t */
#include "mp3dec.h"
#include "audio_mixer.h"
#include "app_player.h"           /* app_player_bad_evt_t 等 */
#include "player_logic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 常量 ==================== */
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
    uint8_t  src;            /* PL_CMD_PLAY: 在哪个歌单源里(ncm_source_t); 别的命令不看 */
    int32_t  index;
} pl_qmsg_t;

/* 一条命令让当前这首歌怎么着: 不变 / 换成 next_index 那首 / 停 */
typedef enum { PLACT_NONE = 0, PLACT_SWITCH, PLACT_STOP } pl_act_t;


/* 取地址的结果 */
enum { PLURL_OK = 0, PLURL_FAIL = -1, PLURL_ACTED = 1 };
/* 读网络这一步的返回 */
enum { PLW_IDLE = 0, PLW_DATA = 1, PLW_STALL = 2 };
/* 主循环的返回 */
enum { PLR_DONE = 0, PLR_ACTED = 1, PLR_STALLED = 2, PLR_PAUSED = 3 };

/* ==================== 状态(都由播放器任务改; 别的任务只读下面注明的那几个) ==================== */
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

/* 预取的下一首(s_pf): 走到哪一步、为它取地址试了几次、为了找到它跳过了几首 */
typedef struct {
    pl_seg_t  seg;
    uint8_t   state;                    /* pl_pf_t */
    unsigned  attempt;                  /* 取地址试到第几次 */
    int64_t   asked_at;                 /* 发出取地址请求的时刻 */
    int64_t   retry_at;                 /* 取地址失败后, 到这个时刻再试 */
    int64_t   t_begin;                  /* 开始预取的时刻 */
    unsigned  skips;                    /* 为了找到这一首, 中间跳过了几首播不了的 */
    bool      touched;                  /* 这一次播放里预取有没有盯上一首歌(后来放手了也算) */
} pl_prefetch_t;

typedef struct {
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
} pl_st_t;

/* 给别的任务读的快照(别的任务只读这一份) */
typedef struct {
    uint8_t  state;
    int32_t  index;
    uint32_t duration_ms;
    uint64_t frames;                   /* cum_frames 的快照(每推一次 PCM 更新) */
    uint64_t paused_frames;            /* 暂停那一刻已经播出去的帧数 */
    bool     active;                   /* 音源是不是在出声 */
} pl_snap_t;

/* ==================== app_player.c 提供 ==================== */
void publish(cube_player_state_t st, cube_player_toast_t toast);
void source_on(void);
void source_off(void);
void source_off_faded(void);
void source_off_paused(void);
uint64_t played_frames(void);
uint32_t position_ms(void);
size_t pcm_free(void);
void set_cum_frames(uint64_t v);
int64_t now_us(void);
/* 当前这首歌在哪个歌单源里(定义在 app_player.c; 与混音器音源 s_src 不是一回事)。写: 播放器任务(办"播放"命令时);
 * 读: 任意任务(一个字节) */
extern uint8_t s_lib_src;
/* 当前播放的歌单源里的歌: 下面的都按 s_lib_src 取(2026-11-30 之前只有"我喜欢的音乐"一个源) */
uint32_t lib_count(void);
cube_lib_state_t lib_state(void);
const ncm_song_info_t *lib_song(size_t index);
void lib_mark_unplayable(size_t index);       /* 播放器试过某一首: 取不到地址 */
pl_act_t poll_cmd(int32_t *next_index);
pl_act_t wait_cmd(uint32_t ms, int32_t *next_index);

/* ==================== player_stream.c 提供 ==================== */
bool bufs_ready(void);
uint64_t wr_abs(void);
size_t cur_in_ring(void);
void song_state_reset(void);
bool stream_reset(void);
void stream_seek(uint64_t byte_pos, uint64_t frames);
void seg_start(pl_seg_t *s, int32_t index, const ncm_song_info_t *info, const ncm_song_url_t *u, int64_t url_at);
void seg_close(pl_seg_t *s);
const char *pf_word(unsigned st);
esp_http_client_handle_t http_open(const char *url, uint64_t from, int *status);
int get_url(uint64_t song_id, ncm_url_result_t *r, pl_act_t *act, int32_t *next_index);
void prefetch_drop(void);
void prefetch_not_playable(const ncm_song_url_t *u);
void prefetch_begin(void);
void prefetch_open(void);
void prefetch_tick(void);
void adopt_prefetch(void);
int writer_step(void);

/* ==================== player_decode.c 提供 ==================== */
bool decode_some(bool *seg_done);
void progress_update(void);

/* ==================== player_diag.c 提供(采集点在播放器任务里调; 读取在别的任务里) ==================== */
void player_diag_note_decode(int64_t t0);        /* 解了一帧(成功与否都算) */
void player_diag_note_rs(int64_t t0);            /* 重采样 + 写混音器用了多久 */
void player_diag_note_bad(uint64_t pos_before, const uint8_t *start_p, int left_orig, size_t used, int rc,
                          int reserv_before);    /* 这一帧解不出来 */
void player_diag_note_read(int64_t t0);        /* 读了一次网络 */
void player_diag_note_rx(int n, uint32_t rx);    /* 写进去 n 字节(这一段到现在共 rx): 读取长短、排障抓取 */
void player_diag_log_buf(int64_t *last_log);     /* 每 2 秒一行水位日志 */
void player_diag_auto_rec(bool reference_mode, int64_t rem_ms);   /* 调试: 淡出开始时自动录 10 秒 */

/* ==================== 共享的变量(定义在 app_player.c; 并发语义见文件头) ==================== */
extern audio_source_handle_t s_src;
extern pl_st_t       s_st;
extern pl_seg_t      s_cur;
extern pl_prefetch_t s_pf;
extern unsigned      s_skips;
extern uint32_t      s_drain_underruns;
extern player_fade_t s_fade;
extern bool          s_want_pause;          /* 播放中收到"暂停": 下一圈循环就办 */
extern bool          s_paused;
extern uint64_t      s_resume_from;         /* 续播要用的文件字节位置 */
extern uint64_t      s_resume_frames;
extern volatile bool s_debug_drop;          /* 调试开关(控制台任务写, 播放器任务读): 下一圈循环假装断线 */
extern volatile bool s_debug_nopredict;     /* ……假装算不出还剩多久(验证没有预取 / 长淡出的那条路) */
extern volatile bool s_debug_rec;           /* ……淡出开始时自动录 10 秒混音器的输出 */
extern bool          s_rec_done;            /* 调试: 这一首已经自动录过了(每首只录一次) */
extern portMUX_TYPE  s_snap_mux;
extern pl_snap_t     s_snap;

#ifdef __cplusplus
}
#endif
