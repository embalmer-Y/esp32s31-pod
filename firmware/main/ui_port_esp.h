/*
 * ui_port_esp.h —— ui_model.h 设备后端给装配层的入口(main/ 内使用)
 */
#pragma once

#include <esp_err.h>
#include "drv_touch.h"
#include "ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化后端(在 app_ui_start 之前调用) */
esp_err_t ui_port_init(void);

/* 启动触摸输入设备(在 app_ui_start 之后调用) */
esp_err_t ui_port_touch_start(void);

/* 切换当前显示的页面(main/flow.c 决定; CLI 调试时也可直接调) */
void ui_port_set_page(ui_page_t page);

/* LVGL 已启动(字符串写入从此要与 LVGL 任务互斥); app_ui_start 成功后调用一次 */
void ui_port_ui_ready(void);

/* CLI 排障: 读一拍触摸 / 边沿日志开关 / 累计读失败次数 */
esp_err_t ui_port_touch_sample(drv_touch_sample_t *out);
/* 调试: 注入一次触摸 —— dur_ms 内从 (x0, y0) 匀速移到 (x1, y1) 然后松开(点一下 = 起终点相同) */
esp_err_t ui_port_touch_inject(int x0, int y0, int x1, int y1, int dur_ms);
void ui_port_touch_log(bool on);
bool ui_port_touch_log_enabled(void);
uint32_t ui_port_touch_fail_count(void);

#ifdef __cplusplus
}
#endif
