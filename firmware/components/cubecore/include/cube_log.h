/*
 * cube_log.h —— 日志限频(只有内联函数; 纯 C)
 *
 * 排障日志里"同类错误刷屏"的几种限频写法, 原来各处各写一份, 收成三个判断:
 *   - 前 limit 次都打, 之后不打            → cube_log_firstn(count, limit)
 *   - 第 1 次打, 之后每 period 次打一次     → cube_log_every_n(count, period)
 *   - 距上次打已过 interval_ms              → cube_log_elapsed_ms(&last, now_ms, interval_ms)
 * 调用方自己保管计数 / 时间戳; 这几个函数只做判断, 不打日志。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* count 从 1 开始计 */
static inline bool cube_log_firstn(unsigned count, unsigned limit)
{
    return count <= limit;
}

/* count 从 1 开始计: 第 1 次与第 period、2×period … 次为真 */
static inline bool cube_log_every_n(unsigned count, unsigned period)
{
    return count == 1 || (period != 0 && count % period == 0);
}

/* 到点了为真, 并把 *last_ms 更新成 now_ms(只在为真时更新 —— 调用方在它为真时打日志) */
static inline bool cube_log_elapsed_ms(uint32_t *last_ms, uint32_t now_ms, uint32_t interval_ms)
{
    if (*last_ms != 0 && now_ms - *last_ms < interval_ms) return false;
    *last_ms = now_ms;
    return true;
}

#ifdef __cplusplus
}
#endif
