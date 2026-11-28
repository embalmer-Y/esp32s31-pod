/*
 * axp2101.h —— X-Powers AXP2101 PMIC 寄存器驱动(drv_board 内部, S31 Pod 专用)
 *
 * 乐鑫生态无现成驱动(2026-11-27 核查: IDF v6.1.1 不含 PMIC 组件, espressif 组织
 * 无 PMIC 仓库, 组件库 espressif/esp_pmic 不存在), 本驱动按芯片手册寄存器语义
 * 自写。寄存器地址/位定义以《AXP2101 Datasheet V1.4_en》§6.13 为准, 并与两份
 * 公开实现交叉核对(只核对事实, 未复制代码):
 *   - github.com/lewisxhe/XPowersLib (MIT) src/XPowersAXP2101.hpp
 *   - github.com/kevin-assen/axp2101 (MIT) axp2101_registers.h
 *
 * 安全策略(板厂硬件说明 §5: 不应仅凭输出名称调整电源轨的电压或开关状态):
 *   本驱动【不写】任何电源轨(0x80~0x99)/充电(0x61~0x6A)/按键开关机(0x22~0x27)/
 *   复位关机(0x10)寄存器。仅有两种写操作:
 *     1. 中断状态回写(0x48~0x4A 为 RW1C, 写 1 清除; 芯片要求读后清);
 *     2. 打开 VBUS 电压测量通道(0x30[2], 读-改-写; 纯测量, 默认关)。
 * 芯片没有手册登记的芯片 ID 寄存器: 0x03 在两份公开实现中读出 0x4A, 本驱动只把
 * 它当软校验(不符仅告警)。
 * 验证状态(如实; esp-cube 首板 2026-11-28): ic_type=0x4A 读回, 状态/ADC/电量计读数正常,
 * VBUS 测量通道可开(并被用作"AMOLED 是否点亮"的电流旁证); 中断状态读取/清除走通。
 * 按键事件的端到端(电源键短按/长按 → CUBE_EVT_KEY)【没有人手实测过】。
 */
#pragma once

#include <stdint.h>
#include <esp_err.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 寄存器地址(手册 V1.4 §6.13.1) ---- */
#define AXP2101_REG_IC_TYPE      0x03   /* 手册未登记; 公开实现读出 0x4A */
#define AXP2101_REG_PWRON_STATUS 0x20   /* 本次开机来源(只读) */
#define AXP2101_REG_PWOFF_STATUS 0x21   /* 上次关机来源(只读) */
#define AXP2101_REG_IRQ_LEVEL    0x27   /* 按键时长配置(只读) */
#define AXP2101_REG_ADC_EN       0x30   /* ADC 通道使能 */
#define AXP2101_REG_VBAT_H       0x34   /* VBAT ADC 高字节(低字节 = 0x35) */
#define AXP2101_REG_VBUS_H       0x38   /* VBUS ADC 高字节(低字节 = 0x39) */
#define AXP2101_REG_IRQ_ST0      0x48   /* 中断状态 0/1/2 = 0x48/0x49/0x4A */
#define AXP2101_REG_IRQ_ST1      0x49
#define AXP2101_REG_IRQ_ST2      0x4A
#define AXP2101_REG_SOC          0xA4   /* 电量百分比 */

/* ---- 0x00 PMU 状态 1 位 ---- */
#define AXP2101_ST1_VBUS_GOOD       0x20u   /* VBUS 输入有效 */
#define AXP2101_ST1_BATFET_OPEN     0x10u
#define AXP2101_ST1_BAT_PRESENT     0x08u
#define AXP2101_ST1_BAT_ACTIVE      0x04u

/* ---- 0x01 PMU 状态 2 位 ---- */
#define AXP2101_ST2_SYS_ON          0x10u   /* 系统处于开机态 */
#define AXP2101_ST2_VINDPM          0x08u
#define AXP2101_ST2_DIR_SHIFT       5       /* [6:5] 电流方向: 0 待机 1 充电 2 放电 */
#define AXP2101_ST2_DIR_MASK        0x60u
#define AXP2101_ST2_CHG_MASK        0x07u   /* [2:0]: 0 涓流 1 预充 2 恒流 3 恒压 4 完成 5 未充电 */

typedef struct {
    i2c_master_bus_handle_t bus;   /* 已建好的 I2C 主机总线 */
    uint16_t addr;                 /* 7 位从地址(0x34) */
    uint32_t i2c_speed_hz;
} axp2101_cfg_t;

/* 探测 + 芯片 ID 软校验 + 打开 VBUS 测量通道 + 清积压中断 + 开机诊断日志(幂等) */
esp_err_t axp2101_init(const axp2101_cfg_t *cfg);

/* 读状态 1(0x00)/状态 2(0x01) */
esp_err_t axp2101_read_status(uint8_t *st1, uint8_t *st2);

/* 14 位 ADC 读数(1 mV/LSB): reg_h = AXP2101_REG_VBAT_H / AXP2101_REG_VBUS_H。
 * 手册 §6.10: 必须先读高字节(锁存)再读低字节 */
esp_err_t axp2101_read_adc_mv(uint8_t reg_h, uint16_t *mv);

/* 电量计百分比(0xA4): 0~100; 读数超出范围返回 ESP_ERR_INVALID_RESPONSE */
esp_err_t axp2101_read_percent(uint8_t *percent);

/* 读三字节中断状态(0x48/0x49/0x4A)并逐个写 1 清除。位定义见 drv_board.h */
esp_err_t axp2101_irq_read_clear(uint8_t st[3]);

#ifdef __cplusplus
}
#endif
