/*
 * ui_port_internal.h —— 界面模型后端的内部约定(装配层 main/ 内部; 2026-11-29 架构重构批次 F 从 ui_port_esp.c 拆出)
 *
 * ui_model.h 的设备后端原来是 634 行的一个文件, 现在按"谁管哪一段"分四个文件; 对外只有 ui_port_esp.h:
 *   ui_port_model.c     事件 → 界面数据模型(单写者)、每秒节拍、页面切换、与事件词汇表的数值一致性断言
 *   ui_port_ctl.c       ui_ctl_* 控制请求 → 转给混音器 / 面板 / 登录态 / 歌单 / 播放器
 *   ui_port_display.c   熄屏 / 亮屏、界面锁的统一封装
 *   ui_port_touch.c     触摸输入设备 + 调试注入
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"        /* TickType_t */

#include "ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 全机唯一的界面数据模型(定义在 ui_port_model.c)。写的规则见 ui_model.h: 这四个文件之外没有人写它;
 * 字符串只在持 ui_model_lock 时写, int / bool / 枚举按原子读写 */
extern ui_model_t s_model;

/* 模型里的字符串字段: 按字符边界截断(歌名、歌手、昵称是 UTF-8, 按字节截会留下半个字符) */
void copy_str(char *dst, size_t cap, const char *src);

/* ---- 界面锁(ui_port_display.c) ----
 * 模型里的字符串和 LVGL 对象都由 LVGL 任务刷, 别的任务要动它们得先拿 LVGL 锁。事件回调所在的任务不能被渲染
 * 卡住, 所以写模型的那几个调用用"不等待"的拿法, 拿不到就放弃这一笔(调用方多半会再来)。两类用法, 区别只在
 * "LVGL 还没起来(无屏运行)时"怎么办:
 *   ui_model_lock / ui_model_unlock —— 写界面数据模型: 没起来就没有并发读者, 不拿锁直接算成功(配对的 unlock 也不做事);
 *   ui_lvgl_lock / ui_lvgl_unlock   —— 动 LVGL 对象或面板(输入设备、亮度): 一律真拿, 拿不到由调用方处理。
 * ticks = 0 表示不等待。 */
bool ui_model_lock(TickType_t ticks);
void ui_model_unlock(void);
bool ui_lvgl_lock(TickType_t ticks);
void ui_lvgl_unlock(void);

#ifdef __cplusplus
}
#endif
