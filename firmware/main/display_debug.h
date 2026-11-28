/*
 * display_debug.h —— 显示链路人工排查命令(装配层, main/display_debug.c)
 *
 * 面板点没点亮只能人眼确认: 这里给 CLI 提供绕开 LVGL 的面板直写手段,
 * 一次烧录即可在板上分段排查(搬自 esp-cube; esp-pod 恒编译)。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* CLI `disp`: bars 彩条 | solid <hex565> 纯色 | bl <0-100> 亮度 | off/on 关/开显示
 * | cmd <hex命令> [hex参数...] 原始面板命令 | ui 恢复 LVGL 刷屏。
 * 恒返回 true(已处理)。 */
bool display_debug_cmd(const char *arg);

#ifdef __cplusplus
}
#endif
