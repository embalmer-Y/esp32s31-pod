/*
 * keys.h —— 按键的产品语义(装配层, main/keys.c)
 *
 * 全机只有这一处解释按键(DESIGN.md §2)。板级监测(app_board)只把"哪个键、短按还是长按"发成
 * CUBE_EVT_KEY, 这里订阅它:
 *   电源键  短按 = 音量 +5%           长按通知 = 关机前保存设置(开关机本身由电源管理芯片硬件执行)
 *   底部键  短按 = 音量 −5%           长按     = 亮屏 / 熄屏
 * 控制台的 `key sim ...` 发的是同一个事件, 所以没有手指也能把这一层在板上跑一遍。
 */
#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 订阅按键事件(在 ui_port_init 之后调用: 语义落到数据模型和混音器上) */
esp_err_t keys_start(void);

#ifdef __cplusplus
}
#endif
