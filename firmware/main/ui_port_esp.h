/*
 * ui_port_esp.h —— ui_model.h 设备后端给装配层的入口(main/ 内使用)
 *
 * 后端按"谁管哪一段"分四个文件(2026-11-29 架构重构批次 F; 内部约定见 ui_port_internal.h):
 *   ui_port_model.c    事件 → 界面数据模型、每秒节拍          —— ui_port_init / ui_port_set_page / ui_model
 *   ui_port_display.c  熄屏 / 亮屏、界面锁                      —— ui_port_ui_ready / ui_port_set_screen_off
 *   ui_port_touch.c    触摸输入设备 + 调试注入                  —— ui_port_touch_*
 *   ui_port_ctl.c      ui_ctl_* 控制请求(契约声明在 ui_model.h)  —— ui_ctl_*
 */
#pragma once

#include <esp_err.h>
#include <stddef.h>
#include "drv_touch.h"
#include "ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化后端(在 app_ui_start 之前调用) */
esp_err_t ui_port_init(void);

/* 启动触摸输入设备(在 app_ui_start 之后调用)。芯片起不来才算失败; 输入设备一时拿不到 LVGL 锁不算 ——
 * 之后每 2 秒自动接着建, 建成为止(2026-12-01: 原来只等 100ms 就悄悄放弃, 整次开机没有触摸) */
esp_err_t ui_port_touch_start(void);

/* 切换当前显示的页面(main/shell.c 决定; CLI 调试时也可直接调) */
void ui_port_set_page(ui_page_t page);

/* LVGL 已启动(字符串写入从此要与 LVGL 任务互斥); app_ui_start 成功后调用一次 */
void ui_port_ui_ready(void);

/* 熄屏 / 亮屏(底部按键长按, main/shell.c): 熄屏时面板关显示、不再刷屏、触摸不响应; 播放照常。
 * 自己拿 LVGL 锁, 可在别的任务里调。没做成(没有屏幕)时状态不变, 只打告警 */
void ui_port_set_screen_off(bool off);
bool ui_port_screen_off(void);

/* 开机以来每一帧的耗时统计(排障: LVGL 锁一次最长被占多久 —— 刷一帧的全程都持着锁) */
#define UI_FRAME_SLOW_N 12
typedef struct {
    uint32_t frames;           /* 统计到的帧数(从 ui_port_ui_ready 起) */
    uint32_t max_ms;           /* 最慢的一帧: 重绘 + 传输 */
    uint32_t max_at_ms;        /* 它出现在开机后多少毫秒 */
    uint32_t last_ms;          /* 最近一帧 */
    uint32_t slow_count;       /* 超过 100ms 的帧一共几帧 */
    uint32_t slow_n;           /* 下面两个数组里记了几条(最先出现的 UI_FRAME_SLOW_N 条) */
    uint32_t slow_ms[UI_FRAME_SLOW_N];
    uint32_t slow_at[UI_FRAME_SLOW_N];
} ui_frame_stats_t;
void ui_port_frame_stats(ui_frame_stats_t *out);

/* CLI 排障: 读一拍触摸 / 输入设备状态一行 / 边沿日志开关 / 累计读失败次数 */
esp_err_t ui_port_touch_sample(drv_touch_sample_t *out);
void ui_port_touch_diag(char *buf, size_t cap);
/* 调试: 注入一次触摸 —— dur_ms 内从 (x0, y0) 匀速移到 (x1, y1) 然后松开(点一下 = 起终点相同)。
 * 输入设备没建起来(或上一拍注入还没被取走)时返回 ESP_ERR_INVALID_STATE */
esp_err_t ui_port_touch_inject(int x0, int y0, int x1, int y1, int dur_ms);
void ui_port_touch_log(bool on);
bool ui_port_touch_log_enabled(void);
uint32_t ui_port_touch_fail_count(void);

#ifdef __cplusplus
}
#endif
