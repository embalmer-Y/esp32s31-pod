/*
 * drv_audio.h —— 音频驱动层(S31 Pod: CS43131 DAC, 耳机直出; 实现见 drv_audio.c)
 *
 * 职责:
 *   - 播放通道(48k/2ch)初始化, 音量、耳机放行/静音;
 *   - DAC 空闲自动下电(省电), 来信号自动上电;
 *   - 对 app_audio(混音器)提供阻塞式写 —— 混音器以写入为节拍。
 * 没有录音通道(esp-pod 不做语音, PDM 麦不初始化)。
 *
 * 板载链路: I2S1 → CS43131(DAC, I2C1 控制, 板载 24.576MHz 晶振) → 耳机直出, 无功放。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int sample_rate;         /* 播放采样率(混音引擎主时钟; 本板只支持 48000) */
    int channels;            /* 2 */
} drv_audio_cfg_t;

/* 运行状态快照(只读, 调试/排障用; 不会碰 I2C) */
typedef struct {
    bool ready;              /* 全链路初始化完成 */
    bool hp_on;              /* 耳机放行(未静音) */
    bool dac_sleeping;       /* DAC 已按空闲下电序列关掉耳放与串行接口 */
    const char *dac_state;   /* 空闲下电状态机当前状态: run/sleep_ramp/sleep_hp_wait/sleep/wake_settle */
} drv_audio_state_t;

/* 初始化 I2S1 + CS43131(幂等); 成功后耳机放大器已上电但处于静音,
 * 由 drv_audio_pa_set(true) 放行 */
esp_err_t drv_audio_init(const drv_audio_cfg_t *cfg);

/* 阻塞式输出 PCM(交错 int16, 帧数 frames; 返回实际写入帧数)
 * 混音器以本函数为节拍: DMA 缓冲满时阻塞, 天然形成 10ms pacing */
int drv_audio_output(const int16_t *samples, int frames);

/* 音量(0-100): 写 CS43131 的 PCM 数字衰减。本项目混音器在数字域统一控音量,
 * codec 常驻 100(=0dB) */
esp_err_t drv_audio_set_volume(int vol);

/* 耳机放行/静音(S31 Pod 无功放: 语义 = 解除/置 PCM 软斜坡静音位)。
 * 上电顺序 = 混音任务起来后才放行(否则开头是垃圾数据) */
esp_err_t drv_audio_pa_set(bool on);

void drv_audio_get_state(drv_audio_state_t *out);

/* 调试: 读 CS43131 三个关键寄存器并打印(只读 I2C, 用于"耳机不响"分段定位):
 * 0x020000 电源域 PDN 位 / 0x090003 PCM 路径控制(静音位) / 0x080046 耳机 pop-free 设置 */
void drv_audio_dump_dac(void);

#ifdef __cplusplus
}
#endif
