/*
 * cube_event_bus.h —— 事件总线(纯基础设施, 不认识任何具体事件)
 *
 * 发布 / 订阅, 进程内、同步派发:
 *   - 订阅回调在【发布者任务上下文】同步执行, 回调必须短小、不得阻塞
 *     (2026-11-29 记: 现有订阅者里有的会在回调里等界面锁, 最长 500 毫秒 —— 这是调用方的问题, 留在台账里);
 *   - payload 指针仅在回调执行期间有效, 订阅者如需持有必须自行拷贝;
 *   - 线程安全(spinlock 保护订阅表; 派发时先给订阅表拍快照, 回调里再订阅 / 退订不会死锁)。
 *
 * 事件号和事件类型不在这里: 全机的事件词汇表是 pod_events 组件的 pod_events.h(任何层可依赖)。
 * 本层只把事件号当成一个整数 —— 所以 cubecore 不随业务变化。
 *
 * 订阅表是固定大小的(见 .c 里的 CUBE_EVT_MAX_SUBSCRIBERS), 订阅满了会返回 ESP_ERR_NO_MEM 并打错误日志;
 * 同一个回调只占一个槽。用法约定见 DESIGN.md §4.1"模块之间怎么说话"。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int cube_evt_id_t;      /* 事件号: 取值见 pod_events.h 的枚举 */

/* 事件回调原型: data 生命周期仅限回调期间 */
typedef void (*cube_evt_cb_t)(cube_evt_id_t id, const void *data, size_t len, void *user_ctx);

/* 订阅(全量订阅: 事件量级低频, 回调内按 ID 过滤)。返回 ESP_ERR_NO_MEM = 订阅表满 */
esp_err_t cube_event_subscribe(cube_evt_cb_t cb, void *user_ctx);
/* 退订; 没订阅过返回 ESP_ERR_NOT_FOUND */
esp_err_t cube_event_unsubscribe(cube_evt_cb_t cb);
/* 发布(同步派发; data 可为 NULL) */
esp_err_t cube_event_publish(cube_evt_id_t id, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
