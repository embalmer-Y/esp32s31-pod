/*
 * audio_mixer.h —— 软件混音引擎(全机音频单一汇聚点)
 *
 * 数据流(DESIGN.md §5.4):
 *   [NET][TONE] → 各自环形缓冲 → 混音器(10ms 帧, Q15 增益饱和加法)
 *     → master gain → drv_audio_output(I2S1 → CS43131)
 * 实时性: 混音任务固定 core0 高优先级; 唯一阻塞点是 drv_audio_output(节拍)。
 * (搬自 esp-cube; 去掉 ducking、AEC 参考抽头、频谱抽头。)
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>
#include "freertos/FreeRTOS.h"
#include "audio_source.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int sample_rate;         /* 主时钟(默认 48000; 本板 DAC 只支持 48000) */
    int channels;            /* 2 */
} audio_mixer_cfg_t;

typedef struct {
    const char *name;        /* 调试用名("net"/"tone"...) */
    audio_src_type_t type;
    int buffer_ms;           /* 环形缓冲时长(音乐建议 400ms) */
    int prefill_ms;          /* 预填充: 缓冲攒够此时长才开始消耗(jitter buffer,
                              * 防止实时供给速率下缓冲在零点平衡→周期性欠载静音) */
    bool blocking;           /* true: 缓冲满时生产者等待(网络流/提示音任务可阻塞) */
} audio_source_cfg_t;

/* ============ 生命周期 ============ */
esp_err_t audio_mixer_init(const audio_mixer_cfg_t *cfg);
esp_err_t audio_mixer_start(void);              /* 创建混音任务 */
void audio_mixer_stop(void);

/* ============ 音源管理 ============ */
audio_source_handle_t audio_mixer_add_source(const audio_source_cfg_t *cfg);
/* 注: 音源节点创建后运行期不释放(无 remove 接口), 用 set_source_active(false) 停用 */

/* 生产者推入 PCM(交错 int16, 已是主时钟采样率);返回实际接收字节数
 * 环形缓冲满时阻塞等待(blocking=true)或丢弃新数据, 返回值告知调用方 */
size_t audio_mixer_source_write(audio_source_handle_t src,
                                const void *pcm, size_t bytes, TickType_t wait);

/* ============ 控制 ============ */
void audio_mixer_set_master_volume(int percent);    /* 0-100(感知曲线) */
int  audio_mixer_get_master_volume(void);
void audio_mixer_set_source_active(audio_source_handle_t src, bool active);

/* ============ 观测 ============ */

/* 源已缓冲未播字节数(排空判定用): 生产者环排空 ≠ 已播完, 混音环
 * 还有存量(提前判完会让尾音被切) */
size_t audio_mixer_source_buffered(audio_source_handle_t src);

/* 音源在出声期间断粮的次数: 缓冲里不够一拍, 这一声卡是空的(混音器输出静音, 重新攒到预填充
 * 水位才恢复)。断粮一次 = 一次可闻的卡顿; 2026-11-28 用户听出"杂音"后加的计数 */
uint32_t audio_mixer_source_underruns(audio_source_handle_t src);

/* 让一个正在出声的音源在 ms 毫秒内线性淡出到 0, 然后自动停掉(等于到点替调用方调了一次
 * audio_mixer_set_source_active(src, false): 清掉里面剩的 PCM)。用在手动切歌: 正在响的那段音频
 * 已经在混音器里了, 播放器改不了它, 只能由混音器边播边乘斜坡 —— 硬切会咔哒。全机的淡入淡出都是
 * cubecore 的同一种斜坡(cube_ramp_t): 播放器按帧号做(起播淡入、歌的结尾淡出), 这里按拍号做
 * (2026-11-29, 用户定: 统一做淡入淡出)。没在出声的音源不受影响; 调用方等够 ms 毫秒之后再动它 */
void audio_mixer_source_fade_out(audio_source_handle_t src, int ms);

/* ============ 排障: 把混音器的输出录下来(2026-11-28) ============
 * 录的是加了总音量之后、送进 I2S 之前的数字样本(立体声 int16 交错)。传回电脑上既能分析
 * (断粮 / 毛刺 / 底噪), 也能存成 WAV 直接听 —— 分清"杂音"是数字流里就有的, 还是 I2S / DAC /
 * 供电这一段加上去的。seconds 最多 10; 缓冲在 PSRAM, 用完调 free */
esp_err_t audio_mixer_debug_record(int seconds);
bool audio_mixer_debug_recording(void);
size_t audio_mixer_debug_recorded(void);        /* 已录的帧数(立体声) */
const int16_t *audio_mixer_debug_data(void);    /* 立体声交错; 录完到 free 之间有效 */
void audio_mixer_debug_free(void);

#ifdef __cplusplus
}
#endif
