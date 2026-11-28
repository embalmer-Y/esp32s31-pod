/*
 * app_player.h —— 播放器(L3 云服务协议层; DESIGN.md §5.4)
 *
 * 能力: 从"我喜欢的音乐"的第 N 首开始, 按列表循环播放; 取地址 / 连 CDN / 解 MP3 / 重采样到 48k /
 * 推混音器都在播放器任务里做(栈在 PSRAM, 见 cubecore/cube_tasks.h)。
 *   - 播不了的歌(取不到地址 / 不是 MP3)如实跳过, 那一行在歌单里置灰; 连着跳太多首就停;
 *   - 暂停后再续播、读流断了之后, 都按文件字节位置接着来;
 *   - 状态变化经事件总线 CUBE_EVT_PLAYER 发出(含给界面的 toast)。
 *
 * 控制接口可以在任何任务里调(只往命令队列里丢一条, 立刻返回)。判定逻辑在 player_logic.c(纯 C,
 * 宿主可测)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#include "cube_event_bus.h"        /* cube_player_state_t */

#ifdef __cplusplus
extern "C" {
#endif

/* 创建播放器任务和它的混音器音源(要在 audio_mixer_start 之后调) */
esp_err_t app_player_start(void);

/* 从歌单的第 index 首开始播(正在播就切过去)。歌单没载入好 / 序号越界返回错误 */
esp_err_t app_player_play(int32_t index);
/* 播放中 → 暂停; 暂停中 → 续播; 其他状态不做任何事 */
void app_player_toggle(void);
void app_player_next(void);        /* 下一首(列表循环); 没在播不做任何事 */
void app_player_prev(void);        /* 上一首: 这首播了超过 3 秒回到开头, 否则列表里的上一首 */
void app_player_stop(void);        /* 停止 */

cube_player_state_t app_player_state(void);
int32_t app_player_index(void);    /* 当前这首的序号; 没在播 = -1 */
uint32_t app_player_position_ms(void);   /* 当前这首播到第几毫秒(暂停时也准; 没在播 = 0) */
unsigned app_player_stack_high_water(void);   /* 播放器任务的栈高水位(没动过 = 0xFFFFFFFF) */

/* 控制台排障: 让播放器在下一圈循环假装读流断了, 走一遍"续播"的路(结果看日志) */
enum { APP_PLAYER_DEBUG_DROP = 1 };
void app_player_debug(int cmd);

#ifdef __cplusplus
}
#endif
