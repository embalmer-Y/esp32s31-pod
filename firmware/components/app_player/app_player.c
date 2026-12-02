/*
 * app_player.c —— 播放器(DESIGN.md §5.4): 任务、命令、主循环、一首歌的流程、对外接口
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
 *   贴着音频走的在 player_decode.c 做(位置 = 帧在歌里的序号, 推给混音器之前乘上去): 每首歌出声淡入 0.3 秒;
 *   听感上还剩 3 秒时开始结尾淡出(增益按帧的序号算, 所以混音器里压着的那几秒也带着正确的衰减, 曲线连续);
 *   贴着时间走的在混音器里做(位置 = 拍号): 换歌 / 暂停 / 停止时让已经在响的声音淡出 0.15 秒再停(硬切会咔哒)。
 * (初版: 结尾淡出 5 秒、和预取同时触发, 换歌 / 暂停 / 停止都是立即停; 用户试听后改成现在这样。)
 *
 * 可中止: 循环每一圈都看一眼命令队列; 连接建好之后把读超时压到几百毫秒, 免得一条命令等太久。
 * 续播: 每解一帧记一笔定位点(累计输出帧号 ↔ 文件字节位置); 暂停 / 断线 / 地址过期之后,
 *       从"已经播出去的位置"对应的字节重新连。
 *
 * 2026-11-29 架构重构(批次 D): 这个文件原来 1549 行; 现在只留任务、命令、主循环(pump)、一首歌的流程
 * (play_stream / play_from)和对外接口。网络这一边在 player_stream.c, 解码这一边在 player_decode.c,
 * 诊断统计在 player_diag.c —— 分工与共享的状态见 player_internal.h。**还是那一个任务、那些变量**,
 * 拆开只是把代码按"谁管哪一段"放进不同的文件。
 *
 * 不碰闪存: 这个任务的栈在 PSRAM(登录 cookie 由 ncm 任务去取, 这里不读 NVS)。
 * 日志不打播放地址(地址带签名参数)。
 */
#include "app_player.h"
#include "player_logic.h"
#include "player_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"    /* xTaskCreatePinnedToCoreWithCaps(PSRAM 栈) */
#include "freertos/queue.h"
#include "freertos/task.h"

#include "cubecore.h"
#include "pod_events.h"
#include "audio_mixer.h"
#include "ncm_library.h"

static const char *TAG = "player";

/* ==================== 状态 ==================== */

static QueueHandle_t s_q;
static TaskHandle_t  s_task;
audio_source_handle_t s_src;       /* 混音器里的网络音源(player_internal.h) */
static unsigned s_stack_hw = 0xFFFFFFFFu;

pl_seg_t s_cur;                         /* 正在播的这一首(只有播放器任务改) */

pl_prefetch_t s_pf;                          /* 预取的下一首走到哪一步了(见 player_internal.h 的 pl_pf_t) */
unsigned s_skips;                /* 连着跳过了几首播不了的 */
uint32_t s_drain_underruns;      /* 放完一首时混音器必然记的那一次欠载(尾音不足一拍): 不算卡顿, 诊断里扣掉 */
player_fade_t s_fade;          /* 这一首的淡入 / 淡出(位置 = 这一首的输出帧号, 见 player_logic.h) */

bool     s_want_pause;          /* 播放中收到"暂停": 下一圈循环就办 */
bool     s_paused;
uint64_t s_resume_from;         /* 续播要用的文件字节位置 */
uint64_t s_resume_frames;
volatile bool s_debug_drop;     /* 调试: 下一圈循环假装断线(验证续播路径) */
volatile bool s_debug_nopredict; /* 调试: 假装算不出还剩多久(验证没有预取 / 长淡出的那条路) */
volatile bool s_debug_rec;      /* 调试: 淡出开始时自动录 10 秒混音器的输出 */
bool     s_rec_done;           /* 调试: 这一首已经自动录过了(每首只录一次) */

pl_st_t s_st;
portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;
pl_snap_t s_snap;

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

void publish(cube_player_state_t st, cube_player_toast_t toast)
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

void source_on(void)
{
    audio_mixer_set_source_active(s_src, true);
    s_snap.active = true;
}

void source_off(void)
{
    audio_mixer_set_source_active(s_src, false);   /* 顺手清掉里面剩的 PCM */
    s_snap.active = false;
}

/* 让声音停下来 —— 换歌 / 暂停 / 停止都先走这里: 正在响的音频已经在混音器里了, 由混音器按拍号把它淡出去
 * (同一条 cube_ramp; 硬切会咔哒), 等够时间再停。没在出声(暂停中、还没攒够预填充)就不等 */
void fade_out_playing(void)
{
    if (!s_snap.active) return;
    ESP_LOGI(TAG, "fade: %d 毫秒淡出后停声", PL_STOP_FADE_MS);
    audio_mixer_source_fade_out(s_src, PL_STOP_FADE_MS);
    vTaskDelay(pdMS_TO_TICKS(PL_STOP_FADE_MS + 30));
}

void source_off_faded(void)
{
    fade_out_playing();
    source_off();
}


/* 已经播出去的帧数(暂停后取暂停那一刻记下的数) */
uint64_t played_frames(void)
{
    if (!s_snap.active) return s_snap.paused_frames;
    uint64_t cum;
    taskENTER_CRITICAL(&s_snap_mux);
    cum = s_snap.frames;
    taskEXIT_CRITICAL(&s_snap_mux);
    return player_played_frames(cum, audio_mixer_source_buffered(s_src));
}

uint32_t position_ms(void)
{
    return (uint32_t)(played_frames() * 1000ULL / PL_RATE);
}

/* 暂停: 声音淡出去, 记下那时的位置(淡出的这 0.15 秒里还在往前播), 再停
 * (停了之后缓冲被清掉, 就算不出来了) */
void source_off_paused(void)
{
    fade_out_playing();
    s_snap.paused_frames = played_frames();
    source_off();
}

size_t pcm_free(void)
{
    size_t used = audio_mixer_source_buffered(s_src);
    return (used < PL_PCM_CAP_BYTES) ? PL_PCM_CAP_BYTES - used : 0;
}

void set_cum_frames(uint64_t v)
{
    s_st.cum_frames = v;
    taskENTER_CRITICAL(&s_snap_mux);
    s_snap.frames = v;
    taskEXIT_CRITICAL(&s_snap_mux);
}

int64_t now_us(void)
{
    return esp_timer_get_time();
}


/* ==================== 命令 ==================== */

uint8_t s_lib_src = NCM_SRC_LIKED;     /* 当前这首歌在哪个歌单源里(见 player_internal.h) */

/* ---- 当前播放的歌单源里的歌(都按 s_lib_src 取) ---- */
uint32_t lib_count(void)
{
    return (uint32_t)app_ncm_src_count((ncm_source_t)s_lib_src);
}

cube_lib_state_t lib_state(void)
{
    return app_ncm_src_state((ncm_source_t)s_lib_src);
}

const ncm_song_info_t *lib_song(size_t index)
{
    return app_ncm_src_song((ncm_source_t)s_lib_src, index);
}

void lib_mark_unplayable(size_t index)
{
    app_ncm_src_mark_unplayable((ncm_source_t)s_lib_src, index);
}

/* 办一条命令。暂停 / 续播就地办; 其余的告诉调用方"换歌"还是"停" */
static pl_act_t apply_cmd(const pl_qmsg_t *m, int32_t *next_index)
{
    switch (m->cmd) {
    case PL_CMD_STOP:
        return PLACT_STOP;
    case PL_CMD_PLAY:
        s_lib_src = m->src;                      /* 从哪个歌单源开始播: 之后的上一首 / 下一首都在它里面走 */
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
pl_act_t poll_cmd(int32_t *next_index)
{
    pl_qmsg_t m;
    while (xQueueReceive(s_q, &m, 0) == pdTRUE) {
        pl_act_t a = apply_cmd(&m, next_index);
        if (a != PLACT_NONE) return a;
    }
    return PLACT_NONE;
}

/* 等 ms 毫秒, 期间照看命令。返回非 NONE = 有人下了别的命令 */
pl_act_t wait_cmd(uint32_t ms, int32_t *next_index)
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

        player_diag_log_buf(&last_log);           /* 排障: 每 2 秒一行水位与耗时(player_diag.c) */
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
    while (lib_state() == CUBE_LIB_READY || lib_state() == CUBE_LIB_LOADING) {
        if ((uint32_t)cur >= lib_count()) break;
        const ncm_song_info_t *info = lib_song((size_t)cur);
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
            lib_mark_unplayable((size_t)cur);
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
            /* 空闲时来的点播: 先认"哪个歌单源"。之前这里漏了, 只有播放中换歌的那条路(apply_cmd)设过 ——
             * 于是在别的歌单源(每日推荐 / 热门歌曲)里点的第一首歌, 播成的是上一个源里同序号的那首
             * (2026-11-30 界面第三轮验收时发现; 播放中切源一直是对的, 所以之前的验收没撞上) */
            s_lib_src = m.src;
            play_from(m.index);
        }
        /* 其他命令在播放的过程中就地办; 没在播的时候到了就丢掉 */
        unsigned hw = (unsigned)uxTaskGetStackHighWaterMark(NULL);
        if (hw < s_stack_hw) s_stack_hw = hw;
    }
}

/* 歌单没了(退出登录 / 载入失败 / 空歌单): 停。(载入中的进度事件不管: 那时已经到的歌可以播)。
 * 只看当前播放的那个源: 别的源(每日推荐)载入失败不该把正在播的"我喜欢的音乐"停掉 */
static void player_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (id != CUBE_EVT_LIBRARY || data == NULL || len != sizeof(cube_library_evt_t)) return;
    const cube_library_evt_t *e = data;
    if (e->source != s_lib_src) return;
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
    return app_player_play_ex(NCM_SRC_LIKED, index);
}

esp_err_t app_player_play_ex(ncm_source_t src, int32_t index)
{
    if (s_task == NULL || s_q == NULL) return ESP_ERR_INVALID_STATE;
    if (src >= NCM_SRC_COUNT || index < 0 || (uint32_t)index >= app_ncm_src_count(src)) return ESP_ERR_INVALID_ARG;
    pl_qmsg_t m = { .cmd = PL_CMD_PLAY, .src = (uint8_t)src, .index = index };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_NO_MEM;
}

ncm_source_t app_player_source(void)
{
    return (ncm_source_t)s_lib_src;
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

const char *app_player_pf_word(unsigned st)
{
    return pf_word(st);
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
