/*
 * drv_display.h —— CO5300 AMOLED 显示驱动封装(QSPI, S31 Pod)
 *
 * 职责: 总线 + 面板对象创建、亮度(AMOLED 为寄存器亮度, 无背光)、
 *       对 app_ui 暴露 esp_lcd 句柄(lvgl_port 直接复用)。
 * 面板: 鱼鹰 2寸 460x460 AMOLED(IC=CO5300), QSPI 接口(实现 drv_display_qspi.c)。
 *
 * ⚠ 线程约定: LVGL 任务启动后, 下面 set_brightness / sleep 的调用方必须持
 * lvgl_port_lock(与刷屏共用 SPI 总线, 见 drv_display_qspi.c 文件头)。
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <esp_err.h>
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int pixel_clock_hz;      /* QSPI 时钟(40MHz 起步; 面板在旧核心板上的已验证值) */
    int h_res;
    int v_res;
} drv_display_cfg_t;

/* 初始化(幂等): AMOLED 供电时序 → 复位 → SPI 总线 → 原厂顺序初始化表 → 首亮帧 → 点亮 */
esp_err_t drv_display_init(const drv_display_cfg_t *cfg);

/* 获取句柄(供 esp_lvgl_port / 调试直写使用) */
esp_lcd_panel_io_handle_t drv_display_get_io(void);
esp_lcd_panel_handle_t drv_display_get_panel(void);

/* 亮度(0-100, 写 CO5300 亮度寄存器 0x51) */
esp_err_t drv_display_set_brightness(int percent);

/* 显示关闭/恢复(DISPON/DISPOFF, 不进入深度睡眠; 熄屏用) */
esp_err_t drv_display_sleep(bool sleep);

#ifdef __cplusplus
}
#endif
