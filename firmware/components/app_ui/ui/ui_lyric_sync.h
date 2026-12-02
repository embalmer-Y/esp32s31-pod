/*
 * ui_lyric_sync.h —— 歌词时间戳匹配与 7 行窗口映射(纯 C, 不依赖 LVGL, 宿主可测)
 *
 * 规则依据 docs/界面设计方案-v1.md §4.2 与第三轮任务书 §12.3-E:
 *   - 时间戳数组由单曲页在 lyric.version 变化时一次性拷入本地缓存, 之后每 200ms 轮询
 *     只做零加锁二分查找;
 *   - 提前量 UI_LYRIC_LEAD_MS (150ms) 补偿 200ms 轮询半周期;
 *   - 一屏可见 7 行定槽(cur-3 .. cur+3, 中央高亮槽下标 3), 前奏期 cur_line == -1 时
 *     首句预告落在槽 4(cur+1)。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_LYRIC_MAX_LINES   256    /* 歌词时间戳缓存上限(256 × 4B = 1KB) */
#define UI_LYRIC_LEAD_MS     150u   /* 提前量(ms): 补偿 200ms 轮询半周期 */
#define UI_LYRIC_SLOTS       7      /* 屏幕显示 7 行定槽: cur-3 .. cur+3 */
#define UI_LYRIC_CUR_SLOT    3      /* 中央高亮槽下标 */

/* 二分查找满足 times[i] <= pos_ms + lead_ms 的最大下标 i;
 * 前奏期(pos_ms + lead_ms < times[0])或无歌词(times==NULL / count<=0)返回 -1。
 * times 须按非降序排列(若存在同时间戳多行, 返回最后一行) */
int ui_lyric_find_line(const uint32_t *times, int count, uint32_t pos_ms, uint32_t lead_ms);

/* 计算 7 行定槽对应的歌词行号: 槽 k 对应 cur_line + (k - 3); 越界填 -1。
 * 前奏期 cur_line == -1 时: 槽 0..3 为 -1, 槽 4 为 0(首句预告), 槽 5 为 1, 槽 6 为 2 */
void ui_lyric_window_slots(int cur_line, int count, int out_idx[UI_LYRIC_SLOTS]);

/* 无时间戳歌词(UI_LYRIC_UNSYNCED)的 7 槽映射: 从 offset 起依次填 7 行, 越界填 -1 */
void ui_lyric_unsynced_slots(int offset, int count, int out_idx[UI_LYRIC_SLOTS]);

#ifdef __cplusplus
}
#endif
