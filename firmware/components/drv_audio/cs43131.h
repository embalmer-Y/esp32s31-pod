/*
 * cs43131.h —— Cirrus Logic CS43131 DAC 寄存器驱动(S31 Pod 专用, drv_audio 内部)
 *
 * 乐鑫生态没有现成驱动(2026-11-27 核查: esp_codec_dev 1.6.2 与 2.0.0-beta5 均无
 * cs43xx; 组件库
 * 搜 cs43 / cs4313 无结果; esp-adf / esp-iot-solution / esp-dev-kits / esp-bsp /
 * esp-webrtc-solution / esp-box / esp-skainet 文件树无 cs43* 文件; 厂商仓库
 * osptek/devkit-fake_pod_nano_pro 只有硬件文档)。本驱动按芯片手册寄存器语义
 * 自写: 24 位 MAP 地址 + 控制字节的 I2C 帧格式、各电源域 PDN 位、pop-free
 * 上电时序、XTAL_READY/XTAL_ERROR sticky 中断。寄存器取值与下面三份实现交叉
 * 核对一致(只核对事实, 未复制代码):
 *   - github.com/a505283042/FakePod_S31                  (MIT)      src/drivers/audio/cs43131.cpp
 *   - github.com/leosongyyy/night-player-fake-pod-nano   (MIT)      main/core/hardware/audio/cs43131.c
 *   - github.com/errere/cs43131_espidf                  (Unlicense) cs43131.c
 * 只覆盖本项目用到的子集: 48k 家族采样率(板载 24.576MHz 晶振直通 MCLK, 不经
 * PLL)、I2S(Philips) 从机 32bit 时隙、耳机输出、PCM 数字音量与软斜坡静音、
 * 空闲下电/唤醒(关耳机放大器与串行接口, 晶振保持运行)。
 * 未实现: DSD/XSP、PLL、线路输出、关晶振的深度掉电(待首板验证后按需补)。
 *
 * 验证状态(如实; esp-cube 首板 2026-11-28): 芯片 ID 43 13 10 读回、晶振 7ms 就绪、
 * 初始化序列走完、空闲下电状态机 3s 后走完 —— 这些只是"芯片应答"; 上电/掉电时序的
 * 实际听感(出声、爆音、唤醒延迟)【没有人耳验证过】, esp-pod M0 验证。
 * 本文件原样搬自 esp-cube(未改时序), 只加了 cs43131_debug_read()(只读)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    i2c_master_bus_handle_t bus;   /* 已建好的 I2C 主机总线(DAC 专用) */
    uint32_t i2c_speed_hz;         /* 设备速率; 0 = 100kHz(bring-up 口径) */
    int      rst_gpio;             /* RESET(低有效); <0 = 不做硬件复位 */
    uint32_t sample_rate;          /* 当前仅支持 48000 */
    uint8_t  hp_class_h;           /* 0x0B0000 Class H 控制(输出档位, 取值见板级头) */
    uint8_t  hp_out_ctl;           /* 0x080000 耳机输出控制(满幅电压, 取值见板级头) */
} cs43131_cfg_t;

/* 复位 → 地址探测(0x30~0x33) → 芯片识别 → 晶振 → ASP 从机 → PCM/耳机上电。
 * 调用前 I2S 时钟必须已经在跑(从机接口上电前要有 BCLK/LRCK)。
 * 返回时耳机放大器已上电但 PCM 处于软斜坡静音, 由 cs43131_set_mute(false) 放开。 */
esp_err_t cs43131_init(const cs43131_cfg_t *cfg);

/* PCM 软斜坡静音/解除 */
esp_err_t cs43131_set_mute(bool mute);

/* PCM 数字衰减, 0.5dB 步(0 = 0dB, 200 = -100dB; 超出按 200 钳位), 左右声道同值 */
esp_err_t cs43131_set_attenuation_half_db(uint8_t half_db);

/* 0~100 → 线性 dB 衰减(每 1% = 1dB; 100 = 0dB, 0 = -100dB 并静音)。
 * 本项目混音器在数字域统一控音量, codec 常驻 100(=0dB) */
esp_err_t cs43131_set_volume_percent(int vol);

/* ---- 空闲下电/唤醒(分步非阻塞, 由混音节拍驱动, 见 drv_audio.c) ----
 * 手册 Example 5-6 "PCM Pop-Free Power-Down Sequence"(晶振不关)与其配对的上电序列:
 *   sleep_begin  → pop-free 掉电设置 + 软斜坡静音; 之后须等 ≥ CS43131_PDN_MUTE_WAIT_MS
 *   sleep_hp     → 关耳机放大器; 之后须等 ≥ CS43131_HP_PDN_WAIT_MS(放大器真正掉电)
 *   sleep_finish → 关串行接口, 恢复掉电设置默认值(静音位保持, 不会出声)
 *   wake_begin   → pop-free 上电设置 + 串行接口/耳机放大器上电; 之后须等 ≥ CS43131_HP_SETTLE_MS
 *   wake_finish  → 恢复上电设置默认值; unmute 决定 PCM 静音位(与 pa 状态一致)
 * 掉电只是关模拟块电源, 配置寄存器保持(不复位), 唤醒不必重写配置。
 * 所有接口内部互斥(I2C 序列可被多个任务调用)。 */
#define CS43131_PDN_MUTE_WAIT_MS  150    /* sleep_begin → sleep_hp 最短间隔(软斜坡) */
#define CS43131_HP_PDN_WAIT_MS    20     /* sleep_hp → sleep_finish 最短间隔 */
#define CS43131_HP_SETTLE_MS      12     /* wake_begin → wake_finish 最短间隔 */

esp_err_t cs43131_sleep_begin(void);
esp_err_t cs43131_sleep_hp(void);
esp_err_t cs43131_sleep_finish(void);
esp_err_t cs43131_wake_begin(void);
esp_err_t cs43131_wake_finish(bool unmute);
bool cs43131_is_sleeping(void);

/* 调试(只读 I2C): 读三个关键寄存器 —— 0x020000 电源域 PDN 位 / 0x090003 PCM 路径
 * 控制(静音位) / 0x080046 耳机 pop-free 设置。未就绪返回 INVALID_STATE */
esp_err_t cs43131_debug_read(uint8_t *power_down, uint8_t *pcm_path, uint8_t *hp_pdn_ctl);

#ifdef __cplusplus
}
#endif
