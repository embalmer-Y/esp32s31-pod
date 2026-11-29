/*
 * settings.h —— 用户设置(音量、亮度)的保存(装配层, main/settings.c; DESIGN.md §5.5)
 *
 * 这里只管"值记得住": 读出保存的值、改了之后延迟写进 NVS。让音量 / 亮度真正生效是各模块的事
 * (音量 → 混音器, 亮度 → 面板), 入口在 ui_port_esp.c 的 ui_ctl_set_volume / ui_ctl_set_brightness;
 * 按键(main/keys.c)和控制台(main/cli.c)都走那两个入口 —— 所以调音量只有一条路, 存盘也只在一处。
 *
 * 落盘(写 NVS)始终在 esp_timer 任务上做(与 flow.c 的开机定时器同一个任务, 栈约 3.6KB):
 *   - 改动之后 SETTINGS_SAVE_DELAY_MS 写一次, 期间再改就顺延(连按几次音量键只写一次);
 *   - 关机前的保存(电源键长按通知)用 settings_save_now(): 马上写。
 * 写完打印定时器任务的栈高水位, 上板核对这个栈够不够。
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_SAVE_DELAY_MS 2000

/* 读出保存的设置(须在 NVS 初始化之后)。没存过的项是 Kconfig 的默认值; 读不出也只告警 */
esp_err_t settings_init(void);

int  settings_volume(void);            /* 0 ~ 100 */
int  settings_brightness(void);        /* 0 ~ 100 */

/* 记下新值(夹到 0 ~ 100)并安排延迟落盘。不让它生效 */
void settings_set_volume(int percent);
void settings_set_brightness(int percent);

/* 有改动还没写进 NVS */
bool settings_dirty(void);

/* 马上落盘(仍在定时器任务上做, 不过再等延迟) */
void settings_save_now(void);

#ifdef __cplusplus
}
#endif
