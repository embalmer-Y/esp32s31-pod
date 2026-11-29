/*
 * app_board.h —— 板级服务(L2): 按键/电源监测 + RTC 时间桥(S31 Pod 专用)
 *
 * 一个低优先级监测任务统管(20ms 节拍, 任务参数见 cube_tasks.h CUBE_TASK_BOARD_*):
 *   - 底部独立按键: 消抖 → 短按/长按 → CUBE_EVT_KEY;
 *   - PMU(AXP2101)中断脚: 下降沿唤醒 + 2s 慢轮询兜底 → 电源键事件(CUBE_EVT_KEY)、
 *     插拔/充电/电量变化 → CUBE_EVT_BATTERY(只在状态变化时发);
 *   - RTC 回写: 每次收到 CUBE_EVT_TIME_SYNCED, 在秒边界附近把系统时间写回 RTC。
 * 事件在本任务上下文同步派发(订阅者回调须短小不阻塞)。
 *
 * 时间(从 esp-cube 的 app_assist 里拆出"校时 + RTC 桥"这一段, 提醒业务不搬):
 *   - 开机: 系统时间无效(1970 起)而 RTC 有效 → 采用 RTC, 视为已校时;
 *   - 网络: SNTP 由 app_net 负责, 同步成功发 CUBE_EVT_TIME_SYNCED, 本组件只管回写;
 *   - 手动: app_board_set_time()(CLI rtcset, 断网校时)。
 * "时间是否可信"的状态只在本组件(app_board_time_synced)。
 *
 * 不在本层: 按键的产品语义(DESIGN.md §2: 电源键短按 = 音量 +, 底部按键短按 = 音量 −、
 * 长按 = 亮灭屏, 电源键长按 = 保存设置)—— 只在 main/shell.c 实现一处, 订阅 CUBE_EVT_KEY。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "pod_events.h"      /* 事件号与事件类型(词汇表); 总线 API 见 cube_event_bus.h */

#ifdef __cplusplus
extern "C" {
#endif

/* 启动监测任务(须先 drv_board_init; 幂等)。过程中做一次"开机时间源兜底"。
 * 不支持/未就绪返回错误, 调用方只降级 */
esp_err_t app_board_start(void);

/* 开机时采用的时间源: 0=没有可信时间 1=只有系统时钟可信(RTC 芯片无效时才退回这条路)
 * 2=采用了 RTC 芯片(正常情况: RTC 有效就一律以它为准, 见 app_board.c 的说明)。
 * app_board_start 之前为 0 */
int app_board_time_source(void);

/* 时间是否可信(本次上电内校过时, 或采用了 RTC) */
bool app_board_time_synced(void);

/* 手动校时(unix 秒, 本机无网络时的可信时间源; CLI rtcset): 设系统时钟、视为已校时、
 * 回写 RTC(有则写)、发 CUBE_EVT_TIME_SYNCED。SNTP 之后仍以网络时间为准 */
esp_err_t app_board_set_time(int64_t unix_sec);

/* 最近一次电池/充电快照(监测任务周期刷新)。返回 false = 不支持或尚无成功采样 */
bool app_board_battery(cube_battery_t *out);

/* 按键当前是否按住(cube_key_id_t)。电源键只有芯片报的短/长按事件, 按住态未知, 恒 false */
bool app_board_key_down(int key);

#ifdef __cplusplus
}
#endif
