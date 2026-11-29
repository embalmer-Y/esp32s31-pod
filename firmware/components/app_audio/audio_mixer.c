/*
 * audio_mixer.c —— 混音引擎实现
 *
 * 关键实现决策(沿袭 esp-cube, 首板上稳定运行):
 *   1. 【Q15 定点混音】10ms 帧(480帧×2ch), int32 累加 + 饱和;
 *   2. 【阻塞式输出为节拍】drv_audio_output 在 DMA 环满时阻塞, 混音循环自然
 *      与 I2S 消耗速率同步, 无需额外定时器(避免双时钟漂移);
 *   3. 【预填充门】带 jitter buffer 的音源先攒够 prefill 再消耗, 欠载后按低水位恢复。
 * esp-pod 只有一个音乐源(+提示音), 没有 ducking。
 */
#include "audio_mixer.h"

#include <string.h>
#include <stdlib.h>
#include "sdkconfig.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "drv_audio.h"
#include "cubecore.h"
#include "cube_pcm.h"

static const char *TAG = "mixer";

/* ---- 常量 ---- */
#define MIX_FRAME_MS            10
#define MIX_HEALTH_PERIOD_TICKS 1000    /* 遥测周期(×10ms = 10s; 仅 AUDIO_DEBUG 构建打印) */

/* ---- 音源对象 ---- */
struct audio_source {
    char name[8];
    audio_src_type_t type;
    bool blocking;           /* 生产者是否可阻塞(见 audio_source_cfg_t) */
    size_t prefill_bytes;    /* 预填充门限 */
    bool gating;             /* true=未攒够预填充, 混音器暂不消耗 */
    bool gating_full;        /* true=使用完整预填充门限(首次), 欠载恢复用低水位 */
    bool active;
    uint32_t underruns;      /* 出声期间断粮的次数 */
    volatile int fade_req_ms;   /* 使用方写: 请在这么多毫秒内淡出后停掉(见 audio_mixer_source_fade_out); 混音任务读到后清零 */
    int fade_left;           /* 淡出还剩几拍; 0 = 没在淡出(只有混音任务改) */
    int fade_total;
    cube_ringbuf_handle_t rb;
    audio_source_handle_t next;
};

/* ---- 引擎状态 ---- */
static struct {
    audio_mixer_cfg_t cfg;
    audio_source_handle_t sources;  /* 单链表 */
    TaskHandle_t task;
    volatile bool running;
    int master_q15;
    int master_percent;
} s_mixer;

/* 音源链表保护: add_source(生产侧)与混音任务遍历跨核并发。
 * 节点创建后永不释放(无 remove 接口, 见 audio_mixer.h), 因此遍历侧只需
 * 对【链表头快照】加临界区即可安全; 节点内部字段由各自使用方串行访问。 */
static portMUX_TYPE s_list_mux = portMUX_INITIALIZER_UNLOCKED;

/* 10ms 工作缓冲(内部 SRAM, 每 tick 复用; 实时音频路径) */
#if defined(CONFIG_ESP_POD_MIXER_RATE) && CONFIG_ESP_POD_MIXER_RATE > 48000
#error "ESP_POD_MIXER_RATE > 48000 不支持: 本板 DAC 只支持 48k 家族"
#endif
static int16_t s_tmp[MIX_FRAME_MS * 48 * 2];    /* 帧读入 */
static int16_t s_sum[MIX_FRAME_MS * 48 * 2];    /* 求和输出 */
static int16_t s_master[MIX_FRAME_MS * 48 * 2]; /* master gain 后 */

static inline int32_t gain_apply(int32_t sample, int32_t g_q15)
{
    return (sample * g_q15) >> 15;
}

static inline int16_t sat16(int32_t v)
{
    if (v > 32767)  return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static int32_t percent_to_q15(int percent)
{
    /* 感知音量曲线(平方): 50% 听感约为半响 */
    int32_t p = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    return (p * p * 32767) / (100 * 100);
}

/* ================= 音源管理 ================= */
audio_source_handle_t audio_mixer_add_source(const audio_source_cfg_t *cfg)
{
    if (cfg == NULL) return NULL;
    struct audio_source *s = calloc(1, sizeof(*s));
    if (s == NULL) return NULL;
    strncpy(s->name, cfg->name ? cfg->name : "?", sizeof(s->name) - 1);
    s->type = cfg->type;
    s->blocking = cfg->blocking;
    s->prefill_bytes = (size_t)s_mixer.cfg.sample_rate * s_mixer.cfg.channels *
                       sizeof(int16_t) * (cfg->prefill_ms > 0 ? cfg->prefill_ms : 0) / 1000;
    s->gating = (s->prefill_bytes > 0);
    s->gating_full = true;
    s->active = false;                      /* 默认不激活, 由使用方开启 */
    s->rb = cube_ringbuf_create((size_t)s_mixer.cfg.sample_rate *
                                s_mixer.cfg.channels * sizeof(int16_t) *
                                (cfg->buffer_ms > 0 ? cfg->buffer_ms : 200) / 1000);
    if (s->rb == NULL) {
        free(s);
        return NULL;
    }
#if CONFIG_ESP_POD_AUDIO_DEBUG
    ESP_LOGI(TAG, "add_source[%s]: blocking=%d prefill_ms=%d buffer_ms=%d",
             s->name, s->blocking, cfg->prefill_ms, cfg->buffer_ms);
#endif
    /* 原子挂入链表(混音任务可能正在其他核遍历, 见 s_list_mux 注释) */
    portENTER_CRITICAL(&s_list_mux);
    s->next = s_mixer.sources;
    s_mixer.sources = s;
    portEXIT_CRITICAL(&s_list_mux);
    return s;
}

size_t audio_mixer_source_write(audio_source_handle_t src,
                                const void *pcm, size_t bytes, TickType_t wait)
{
    if (src == NULL || pcm == NULL) return 0;
    (void)wait;                     /* 阻塞节奏由混音消耗决定(5ms 轮询), 不用调用方超时 */
    const uint8_t *p = (const uint8_t *)pcm;
    size_t left = bytes;
    while (left > 0) {
        size_t w = cube_ringbuf_write(src->rb, p, left);
        p += w;
        left -= w;
        if (left == 0) break;
        if (!src->blocking) {
            break;   /* 不可阻塞生产者: 丢弃剩余, 保护已缓冲音频 */
        }
        /* 阻塞式生产者(网络流/提示音): 按混音实时消耗节奏推进, 丢弃=破音 */
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return bytes - left;
}

/* 停掉一个音源: 清掉里面剩的 PCM(避免旧数据突播), 下次激活时重新预填充 */
static void source_stop(struct audio_source *s)
{
    s->active = false;
    s->fade_left = 0;
    cube_ringbuf_reset(s->rb);
    s->gating = (s->prefill_bytes > 0);
    s->gating_full = true;
}

void audio_mixer_set_source_active(audio_source_handle_t src, bool active)
{
    if (src == NULL) return;
    if (!active) {
        source_stop(src);
        return;
    }
    src->fade_req_ms = 0;                   /* 上一回没来得及办的请求作废 */
    src->fade_left = 0;
    src->active = true;
    src->gating = (src->prefill_bytes > 0); /* 重新激活需再次预填充 */
    src->gating_full = true;
}

void audio_mixer_source_fade_out(audio_source_handle_t src, int ms)
{
    if (src == NULL || ms <= 0) return;
    src->fade_req_ms = ms;                  /* 混音任务下一拍看到就照办(办的时候清零) */
}

size_t audio_mixer_source_buffered(audio_source_handle_t src)
{
    return (src == NULL) ? 0 : cube_ringbuf_available(src->rb);
}

uint32_t audio_mixer_source_underruns(audio_source_handle_t src)
{
    return (src == NULL) ? 0 : src->underruns;
}

/* ---- 排障录音: 每拍把总音量之后的样本拷一份(PSRAM, 实时路径上只是 1.9KB 的 memcpy) ---- */
static struct {
    int16_t *buf;            /* 立体声交错 */
    size_t   cap;            /* 最多录多少帧 */
    size_t   filled;         /* 已录多少帧 */
    volatile bool on;
} s_rec;

esp_err_t audio_mixer_debug_record(int seconds)
{
    if (seconds <= 0 || seconds > 10) return ESP_ERR_INVALID_ARG;
    if (s_rec.on) return ESP_ERR_INVALID_STATE;
    audio_mixer_debug_free();
    size_t cap = (size_t)seconds * (size_t)s_mixer.cfg.sample_rate;
    s_rec.buf = heap_caps_malloc(cap * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_rec.buf == NULL) return ESP_ERR_NO_MEM;
    s_rec.cap = cap;
    s_rec.filled = 0;
    s_rec.on = true;
    return ESP_OK;
}

bool audio_mixer_debug_recording(void)
{
    return s_rec.on;
}

size_t audio_mixer_debug_recorded(void)
{
    return s_rec.filled;
}

const int16_t *audio_mixer_debug_data(void)
{
    return s_rec.buf;
}

void audio_mixer_debug_free(void)
{
    /* 正在录的时候不释放(混音任务还在写); 录完(或没开始)才回收 */
    if (s_rec.on) return;
    free(s_rec.buf);
    s_rec.buf = NULL;
    s_rec.cap = 0;
    s_rec.filled = 0;
}

/* ================= 混音主循环 ================= */
static uint32_t s_tick_count;   /* 混音节拍累计(应≈100/s, 用于验证输出时钟) */

static void mixer_tick(void)
{
    s_tick_count++;
    const int frames = s_mixer.cfg.sample_rate / 100;   /* 10ms */
    const size_t frame_bytes = (size_t)frames * s_mixer.cfg.channels * sizeof(int16_t);

    memset(s_sum, 0, sizeof(s_sum));

    /* ---- 遍历音源: 拉取 → (淡出斜坡) → 累加(快照遍历, 节点永不释放故安全) ---- */
    portENTER_CRITICAL(&s_list_mux);
    struct audio_source *snap = s_mixer.sources;
    portEXIT_CRITICAL(&s_list_mux);
    for (struct audio_source *s = snap; s != NULL; s = s->next) {
        if (!s->active) continue;
        if (s->fade_req_ms > 0) {
            /* 使用方要这个音源淡出后停掉: 按拍数铺一条斜坡(至少一拍) */
            int beats = s->fade_req_ms / MIX_FRAME_MS;
            s->fade_req_ms = 0;
            s->fade_total = (beats < 1) ? 1 : beats;
            s->fade_left = s->fade_total;
        }
        size_t gate_need = s->gating_full ? s->prefill_bytes
                           : (s->prefill_bytes / 4 > frame_bytes * 2 ? s->prefill_bytes / 4
                                                                     : frame_bytes * 2);
        if (s->gating) {
            /* 预填充门: 首次攒满 prefill; 欠载后只需 1/4 即可快速恢复 */
            if (cube_ringbuf_available(s->rb) >= gate_need) {
                s->gating = false;
                s->gating_full = false;
            } else {
                continue;
            }
        }
        size_t got = cube_ringbuf_read(s->rb, s_tmp, frame_bytes);
        if (got < frame_bytes && s->fade_left > 0) {
            source_stop(s);                  /* 正在淡出, 数据先没了: 直接停, 不算断粮 */
            continue;
        }
        if (got < frame_bytes) {
            /* 欠载: 本 tick 该源静默, 以低水位重新预填充(自愈抖动缓冲) */
            s->underruns++;
            if (s->underruns <= 8) {
                ESP_LOGW(TAG, "src[%s] underrun #%u (buffered %u B)", s->name, (unsigned)s->underruns,
                         (unsigned)got);
            }
            if (s->prefill_bytes > 0) {
                s->gating = true;
                s->gating_full = false;
            }
            continue;
        }
        if (s->fade_left > 0) {
            /* 淡出: 这一拍的增益从 fade_left/fade_total 线性变到 (fade_left-1)/fade_total
             * (第一拍从 1 开始, 最后一拍到 0); 这一拍照常累加输出, 输出完就停 */
            cube_pcm_ramp_gain(s_tmp, (size_t)frames, cube_ramp_step_q15(s->fade_left, s->fade_total),
                               cube_ramp_step_q15(s->fade_left - 1, s->fade_total));
            if (--s->fade_left == 0) {
                source_stop(s);
            }
        }
        const int total = frames * s_mixer.cfg.channels;
        for (int i = 0; i < total; i++) {
            s_sum[i] = sat16((int32_t)s_sum[i] + s_tmp[i]);
        }
    }

    /* ---- master gain ---- */
    int32_t mg = s_mixer.master_q15;
    const int total = frames * s_mixer.cfg.channels;
    for (int i = 0; i < total; i++) {
        s_master[i] = sat16(gain_apply(s_sum[i], mg));
    }

#if CONFIG_ESP_POD_AUDIO_DEBUG
    /* ---- 每 10s 遥测: 输出峰值幅度(数字侧是否静音) + 各音源缓冲水位 ---- */
    {
        static int dbg_cnt;
        if (++dbg_cnt >= MIX_HEALTH_PERIOD_TICKS) {
            dbg_cnt = 0;
            int16_t peak = 0;
            for (int i = 0; i < total; i++) {
                int16_t a = s_master[i] < 0 ? (int16_t)-s_master[i] : s_master[i];
                if (a > peak) peak = a;
            }
            ESP_LOGI(TAG, "dbg: out_peak=%d vol=%d%% ticks=%u", peak,
                     s_mixer.master_percent, (unsigned)s_tick_count);
            for (struct audio_source *s = snap; s != NULL; s = s->next) {
                unsigned buf_ms = (unsigned)(cube_ringbuf_available(s->rb) * 1000 /
                        ((size_t)s_mixer.cfg.sample_rate * s_mixer.cfg.channels * 2));
                ESP_LOGI(TAG, "  src[%s] active=%d buf=%ums%s",
                         s->name, s->active, buf_ms, s->gating ? " (filling)" : "");
            }
        }
    }
#endif

    /* ---- 排障录音: 总音量之后、送 I2S 之前 ---- */
    if (s_rec.on) {
        size_t n = s_rec.cap - s_rec.filled;
        if (n > (size_t)frames) n = (size_t)frames;
        memcpy(s_rec.buf + s_rec.filled * 2, s_master, n * 2 * sizeof(int16_t));
        s_rec.filled += n;
        if (s_rec.filled >= s_rec.cap) s_rec.on = false;
    }

    /* ---- 输出(阻塞=节拍) ---- */
    int written = drv_audio_output(s_master, frames);
    if (written != frames) {
        static int err_cnt;
        if ((err_cnt++ % 100) == 0) {
            ESP_LOGW(TAG, "output underrun");
        }
    }
}

static void mixer_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "mixer task running on core%d @%dHz", xPortGetCoreID(), s_mixer.cfg.sample_rate);
    while (s_mixer.running) {
        mixer_tick();
    }
    vTaskDelete(NULL);
}

/* ================= 生命周期 ================= */
esp_err_t audio_mixer_init(const audio_mixer_cfg_t *cfg)
{
    memset(&s_mixer, 0, sizeof(s_mixer));
    s_mixer.cfg = *cfg;
    s_mixer.master_percent = CONFIG_ESP_POD_DEFAULT_VOLUME;
    s_mixer.master_q15 = percent_to_q15(CONFIG_ESP_POD_DEFAULT_VOLUME);
    if (cfg->sample_rate != 48000 || cfg->channels != 2) {
        return ESP_ERR_NOT_SUPPORTED;      /* 本板 DAC 只支持 48k/立体声 */
    }
    return ESP_OK;
}

esp_err_t audio_mixer_start(void)
{
    if (s_mixer.task != NULL) return ESP_OK;
    s_mixer.running = true;
    /* 栈预分配: 节拍源(全机最高 prio)不允许运行期创建失败, 内部静态链接期占位。 */
    static StaticTask_t s_mixer_tcb;
    static StackType_t s_mixer_stack[CUBE_TASK_MIXER_STACK / sizeof(StackType_t)];
    s_mixer.task = xTaskCreateStaticPinnedToCore(
            mixer_task, CUBE_TASK_MIXER_NAME, CUBE_TASK_MIXER_STACK, NULL,
            CUBE_TASK_MIXER_PRIO, s_mixer_stack, &s_mixer_tcb,
            CUBE_TASK_MIXER_CORE);
    return s_mixer.task != NULL ? ESP_OK : ESP_FAIL;
}

void audio_mixer_stop(void)
{
    s_mixer.running = false;
    s_mixer.task = NULL;    /* 任务自行退出 */
}

void audio_mixer_set_master_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_mixer.master_percent = percent;
    s_mixer.master_q15 = percent_to_q15(percent);
    drv_audio_set_volume(100);  /* codec 模拟级全开, 数字级统一控制 */
    int v = percent;
    cube_event_publish(CUBE_EVT_VOLUME_CHANGED, &v, sizeof(v));
}

int audio_mixer_get_master_volume(void)
{
    return s_mixer.master_percent;
}
