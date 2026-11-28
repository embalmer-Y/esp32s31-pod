/*
 * ui_pages.h —— 页面入口(ui_pages.c; 平台无关, 只依赖 ui_model.h 与 LVGL)
 *
 * 所有函数必须在 LVGL 锁内调用(设备侧 = lvgl_port_lock 持有期间)。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 构建当前页面(屏幕尺寸由装配层传入) */
void ui_pages_create(int h_res, int v_res);

/* 触摸上报: pressed=false 表示松开(x/y 忽略)。页面据此画"跟随手指的圆点" */
void ui_pages_touch(bool pressed, int x, int y);

/* 按数据模型刷新动态文字(页面内也有 1s 定时器自己调) */
void ui_pages_refresh(void);

#ifdef __cplusplus
}
#endif
