/*
 * pcf85063.h —— NXP PCF85063 RTC 寄存器驱动(drv_board 内部, S31 Pod 专用)
 *
 * 乐鑫生态无现成驱动, 本驱动按数据手册寄存器语义自写, 位布局与两份公开实现
 * 交叉核对一致(只核对事实, 未复制代码):
 *   - Linux 主线 drivers/rtc/rtc-pcf85063.c (GPL-2.0; 仅核对寄存器地址/位定义)
 *   - github.com/lewisxhe/SensorLib (MIT) src/time/pcf85063/SensorPCF85063.hpp
 * 只覆盖本项目用到的子集: 七个日历寄存器的连读/连写、振荡器状态。不做软件复位
 * (SR 位会连日历一起清掉, 芯片由 PMU 的 RTCLDO 供电, 断电期间时间照走)。
 * 验证状态(如实; esp-cube 首板 2026-11-28): 首次上电停振标志=1(时间无效, 未采用 ——
 * 行为正确); 写入通路实测通过(rtcset 后读回正确、停振标志清零)。断电重启后靠 RTC
 * 走时【未验证】(只验证过软复位)。
 */
#pragma once

#include <stdint.h>
#include <esp_err.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    i2c_master_bus_handle_t bus;   /* 已建好的 I2C 主机总线 */
    uint16_t addr;                 /* 7 位从地址 */
    uint32_t i2c_speed_hz;
} pcf85063_cfg_t;

/* 地址应答探测 + 七寄存器连读自检(幂等) */
esp_err_t pcf85063_init(const pcf85063_cfg_t *cfg);

/* 从 0x04 起连读 7 字节(秒 分 时 日 星期 月 年, BCD; 格式见 rtc_time.h) */
esp_err_t pcf85063_read(uint8_t regs[7]);

/* 向 0x04 起连写 7 字节, 并保证振荡器不在 STOP 态 */
esp_err_t pcf85063_write(const uint8_t regs[7]);

#ifdef __cplusplus
}
#endif
