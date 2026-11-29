/*
 * app_settings.h —— 用户设置(音量、亮度)的保存(L2; DESIGN.md §5.5)
 *
 * 这里只管"值记得住": 读出保存的值、改了之后延迟写进 NVS。让音量 / 亮度真正生效是各模块的事
 * (音量 → 混音器, 亮度 → 面板), 入口在装配层的 ui_ctl_set_volume / ui_ctl_set_brightness;
 * 按键和控制台都走那两个入口, 所以调音量只有一条路, 存盘也只在一处。
 * NVS 的读写走 app_kv(2026-11-29 之前这个模块在 main/ 里自己读写 NVS)。
 *
 * 落盘(写 NVS)始终在 esp_timer 任务上做(栈约 3.6KB, 在内部 RAM):
 *   - 改动之后 APP_SETTINGS_SAVE_DELAY_MS 写一次, 期间再改就顺延(连按几次音量键只写一次);
 *   - 关机前的保存(电源键长按通知)用 app_settings_save_now(): 马上写。
 * 写完打印定时器任务的栈高水位, 上板核对这个栈够不够。
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_SETTINGS_SAVE_DELAY_MS 2000

/* 读出保存的设置(须在 NVS 初始化之后)。没存过的项是 Kconfig 的默认值; 读不出也只告警 */
esp_err_t app_settings_init(void);

int  app_settings_volume(void);            /* 0 ~ 100 */
int  app_settings_brightness(void);        /* 0 ~ 100 */

/* 记下新值(夹到 0 ~ 100)并安排延迟落盘。不让它生效 */
void app_settings_set_volume(int percent);
void app_settings_set_brightness(int percent);

/* 有改动还没写进 NVS */
bool app_settings_dirty(void);

/* 马上落盘(仍在定时器任务上做, 不过再等延迟) */
void app_settings_save_now(void);

#ifdef __cplusplus
}
#endif
