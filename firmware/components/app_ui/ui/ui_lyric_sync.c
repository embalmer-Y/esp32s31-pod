/*
 * ui_lyric_sync.c —— 歌词时间戳匹配与 5 行窗口映射(纯 C, 不依赖 LVGL; 说明见 ui_lyric_sync.h)
 */
#include <stddef.h>

#include "ui_lyric_sync.h"

int ui_lyric_find_line(const uint32_t *times, int count, uint32_t pos_ms, uint32_t lead_ms)
{
    if (times == NULL || count <= 0) return -1;
    uint64_t target = (uint64_t)pos_ms + (uint64_t)lead_ms;
    if (target < (uint64_t)times[0]) return -1;

    /* 上界二分: 找第一个 > target 的位置 lo, 答案即为 lo - 1 */
    int lo = 0;
    int hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if ((uint64_t)times[mid] <= target) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo - 1;
}

void ui_lyric_window_slots(int cur_line, int count, int out_idx[UI_LYRIC_SLOTS])
{
    if (out_idx == NULL) return;
    if (count <= 0) {
        for (int k = 0; k < UI_LYRIC_SLOTS; k++) out_idx[k] = -1;
        return;
    }
    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        int idx = cur_line + (k - UI_LYRIC_CUR_SLOT);
        out_idx[k] = (idx >= 0 && idx < count) ? idx : -1;
    }
}

void ui_lyric_unsynced_slots(int offset, int count, int out_idx[UI_LYRIC_SLOTS])
{
    if (out_idx == NULL) return;
    if (count <= 0) {
        for (int k = 0; k < UI_LYRIC_SLOTS; k++) out_idx[k] = -1;
        return;
    }
    if (offset < 0) offset = 0;
    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        int idx = offset + k;
        out_idx[k] = (idx < count) ? idx : -1;
    }
}
