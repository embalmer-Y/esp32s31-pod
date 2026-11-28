/*
 * board_logic.h —— 板级服务纯逻辑(按键消抖分类; 无 IDF 依赖)
 *
 * app_board 的监测任务只负责采样和派发, 判定规则全部收在本文件:
 *   - 按键: 原始电平稳定 ≥30ms 才认; 按住达 long_ms 发一次长按, 否则松开算短按。
 * 纯 C, 宿主可测(tools/host_tests.sh test_board_logic)。
 * (搬自 esp-cube; 去掉加速度运动/姿态判定 —— esp-pod 不搬 IMU。)
 * 输入约定: 采样周期固定 20ms 一拍(消抖门限按此设计)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 按键 ==================== */
typedef enum {
    BOARD_KEY_EVT_NONE = 0,
    BOARD_KEY_EVT_DOWN,       /* 消抖后按下 */
    BOARD_KEY_EVT_UP,         /* 消抖后松开, 且本次按压已发过长按 */
    BOARD_KEY_EVT_CLICK,      /* 消抖后松开, 且未达长按阈值(短按) */
    BOARD_KEY_EVT_LONG,       /* 按住达到长按阈值(每次按压最多一次) */
} board_key_evt_t;

typedef struct {
    uint16_t long_ms;         /* 长按阈值 */
    uint16_t raw_ms;          /* 当前原始电平已持续时长 */
    uint16_t held_ms;         /* 稳定按住时长 */
    uint8_t  raw_down;        /* 原始电平(1 = 按下) */
    uint8_t  stable_down;     /* 消抖后的稳定状态 */
    uint8_t  long_fired;      /* 本次按压已发过长按 */
} board_key_t;

/* 原始电平需连续稳定的时长(采样周期 20ms → 连续 2 拍) */
#define BOARD_KEY_DEBOUNCE_MS  30

/* raw_down0 = 上电瞬间的原始电平(视为已稳定, 避免上电误报一次按下) */
void board_key_init(board_key_t *k, uint16_t long_ms, bool raw_down0);

/* 喂一拍原始电平(dt_ms = 距上一拍的时长); 返回本拍事件(至多一个) */
board_key_evt_t board_key_feed(board_key_t *k, bool raw_down, uint16_t dt_ms);

#ifdef __cplusplus
}
#endif
