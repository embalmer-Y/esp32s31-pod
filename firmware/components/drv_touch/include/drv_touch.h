/*
 * drv_touch.h —— CST820 触摸驱动接入(S31 Pod 内置屏)
 *
 * I2C0 系统总线由 drv_board 创建并导出(drv_board_i2c_bus(); PMU/RTC 同线, CST820
 * 7 位地址 0x15); RST/INT 引脚与方向校准宏见 board_pins_s31_pod.h。
 * LVGL indev 由 L5(main/ui_port_touch.c)创建 —— 本层只提供触摸设备与采样读取。
 *
 * 验证状态(如实): esp-cube 首板上初始化通过("cst820 up", IC id 183); 触摸坐标、
 * 方向、手势【都没有人手验证过】。esp-pod 全靠触摸, M0 首板要用 CLI `tp` 与屏上
 * 触摸页实测后校准 BOARD_TP_* 宏。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "driver/i2c_master.h"
#include "esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 一次触摸采样(调试/校准用; LVGL 轮询不经这里) */
typedef struct {
    bool     pressed;      /* 本拍有触点 */
    uint16_t raw_x, raw_y; /* 芯片上报的原始坐标(未做方向变换) */
    uint16_t x, y;         /* 变换后的屏幕坐标(LVGL 看到的) */
    uint8_t  points;       /* 芯片上报的触点数 */
    esp_err_t err;         /* I2C 读结果; 非 ESP_OK 时其余字段无效 */
} drv_touch_sample_t;

/* 在已存在的 I2C 总线上创建 CST820(幂等; 失败降级 = 返回错误, UI 无触摸) */
esp_err_t drv_touch_start(i2c_master_bus_handle_t bus);

/* 触摸句柄(未启动返回 NULL; 只读) */
esp_lcd_touch_handle_t drv_touch_handle(void);

/* 立即读一拍: 原始坐标 + 变换后坐标。与 LVGL 轮询并发时由 I2C 驱动串行化。
 * 未启动返回 ESP_ERR_INVALID_STATE */
esp_err_t drv_touch_sample(drv_touch_sample_t *out);

#ifdef __cplusplus
}
#endif
