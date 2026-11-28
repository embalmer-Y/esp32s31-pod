/*
 * drv_board.h —— 板级系统外设驱动(I2C0 系统总线 / PMIC / RTC / 独立按键)
 *
 * S31 Pod(鱼鹰 FAKE POD NANO PRO)专用: 触摸、AXP2101、PCF85063 同挂 I2C0, 本组件是这条
 * 总线的唯一持有者(厂商硬件说明 §3: 共用一个总线实例), 经 drv_board_i2c_bus() 导出给
 * drv_touch。
 * (搬自 esp-cube 工作区 2026-11-28; esp-pod 去掉了 IMU —— 没有姿态类功能。)
 *
 * 本层只做"寄存器 ↔ 语义": 无任务、不发事件(监测/消抖在 L2 app_board)。
 * PMIC 策略: 只读为主 —— 不写任何电源轨/充电/按键开关机寄存器(详见 axp2101.h)。
 *
 * 验证状态(如实; esp-cube 首板 2026-11-28): 读数全部正常 —— AXP2101 ic_type=0x4A、
 * 电池/充电/VBUS 电压、PCF85063 写入读回一致、底部按键原始电平可读。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <esp_err.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- PMIC 中断状态位(索引 0/1/2 = AXP2101 0x48/0x49/0x4A; 位定义同手册) ---- */
#define DRV_BOARD_IRQ0_SOC_WARN        0xC0u   /* 电量降到告警级 1/2 */
#define DRV_BOARD_IRQ0_GAUGE_NEW_SOC   0x10u
#define DRV_BOARD_IRQ0_BAT_TEMP_MASK   0x0Fu
#define DRV_BOARD_IRQ1_VBUS_INSERT     0x80u
#define DRV_BOARD_IRQ1_VBUS_REMOVE     0x40u
#define DRV_BOARD_IRQ1_BAT_INSERT      0x20u
#define DRV_BOARD_IRQ1_BAT_REMOVE      0x10u
#define DRV_BOARD_IRQ1_PON_SHORT       0x08u   /* 电源键短按 */
#define DRV_BOARD_IRQ1_PON_LONG        0x04u   /* 电源键长按 */
#define DRV_BOARD_IRQ2_WDT_EXPIRE      0x80u
#define DRV_BOARD_IRQ2_LDO_OC          0x40u
#define DRV_BOARD_IRQ2_CHG_DONE        0x10u
#define DRV_BOARD_IRQ2_CHG_START       0x08u
#define DRV_BOARD_IRQ2_DIE_OT1          0x04u
#define DRV_BOARD_IRQ2_CHG_TIMER        0x02u
#define DRV_BOARD_IRQ2_BAT_OVP          0x01u

/* 充电阶段(AXP2101 0x01[2:0]) */
typedef enum {
    DRV_BOARD_CHG_TRICKLE = 0,
    DRV_BOARD_CHG_PRECHARGE = 1,
    DRV_BOARD_CHG_CC = 2,
    DRV_BOARD_CHG_CV = 3,
    DRV_BOARD_CHG_DONE = 4,
    DRV_BOARD_CHG_NOT = 5,
} drv_board_chg_t;

/* 电池方向(AXP2101 0x01[6:5]) */
typedef enum {
    DRV_BOARD_BAT_STANDBY = 0,
    DRV_BOARD_BAT_CHARGE = 1,
    DRV_BOARD_BAT_DISCHARGE = 2,
} drv_board_bat_dir_t;

/* 电池/充电一次读数(PMIC 状态寄存器 + VBAT/VBUS ADC + 电量计) */
typedef struct {
    bool     vbus_good;        /* VBUS 输入有效 */
    bool     bat_present;
    uint8_t  chg;              /* drv_board_chg_t */
    uint8_t  bat_dir;          /* drv_board_bat_dir_t */
    uint16_t vbat_mv;
    uint16_t vbus_mv;          /* 0 = 无 VBUS 或测量通道未开 */
    uint8_t  percent;          /* 0~100; 0xFF = 电量计读数无效 */
} drv_board_batt_t;

typedef struct {
    uint8_t st[3];             /* 读出即清(RW1C 回写); 位见 DRV_BOARD_IRQ* */
} drv_board_pmu_irq_t;

/* 建系统 I2C 总线并逐个探测器件(幂等)。总线建不起来才返回错误; 单个器件
 * 探测失败只降级该器件(日志), 总线照常导出给触摸 */
esp_err_t drv_board_init(void);

/* 系统 I2C 总线句柄(未初始化/本板不适用 = NULL) */
i2c_master_bus_handle_t drv_board_i2c_bus(void);

bool drv_board_has_pmic(void);
bool drv_board_has_rtc(void);

/* PMIC: 电池/充电读数。ADC/电量计单项读失败只留缺省值, 不整体报错 */
esp_err_t drv_board_pmu_read(drv_board_batt_t *out);

/* PMIC: 读三字节中断状态并写 1 清除 */
esp_err_t drv_board_pmu_irq_read_clear(drv_board_pmu_irq_t *st);

/* RTC: 读日历。*valid = 振荡器未停振 且 日历字段合法 且 年份在有效区间;
 * 芯片应答但时间无效时仍返回 ESP_OK(由 valid 区分) */
esp_err_t drv_board_rtc_read(struct tm *tm, bool *valid);

/* RTC: 写日历(tm 为本地墙钟; 越界返回 INVALID_ARG) */
esp_err_t drv_board_rtc_write(const struct tm *tm);

/* 独立按键当前是否按下(原始电平, 未消抖) */
bool drv_board_btn_pressed(void);

#ifdef __cplusplus
}
#endif
