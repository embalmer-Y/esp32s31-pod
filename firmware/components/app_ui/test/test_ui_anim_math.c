/*
 * test_ui_anim_math.c —— 单曲页播放动画数学计算回归(宿主, 自带 main)
 */
#include <stdio.h>
#include <stdint.h>

#include "ui_anim_math.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static void test_bars_range_and_motion(void)
{
    CHECK(UI_ANIM_TOTAL_W >= 320 && UI_ANIM_TOTAL_W <= 436, "音柱区总宽在 [320, 436]");

    uint16_t h[UI_ANIM_BAR_COUNT];
    uint16_t min_seen[UI_ANIM_BAR_COUNT];
    uint16_t max_seen[UI_ANIM_BAR_COUNT];
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        min_seen[i] = 0xFFFF;
        max_seen[i] = 0;
    }

    for (uint32_t f = 0; f < 120; f++) {
        ui_anim_bars_compute(f, true, 0, h);
        for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
            CHECK(h[i] >= UI_ANIM_BAR_MIN_H && h[i] <= UI_ANIM_BAR_MAX_H, "高度在合法区间内");
            CHECK((h[i] & 1u) == 0u, "高度为偶数(居中无 1px 抖动)");
            if (h[i] < min_seen[i]) min_seen[i] = h[i];
            if (h[i] > max_seen[i]) max_seen[i] = h[i];
        }
    }
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        CHECK(max_seen[i] - min_seen[i] >= 24, "每根音柱都有明显律动幅度");
    }
    /* 中间主条峰值应高于最外侧条 */
    CHECK(max_seen[UI_ANIM_BAR_CENTER] > max_seen[0] &&
          max_seen[UI_ANIM_BAR_CENTER] > max_seen[UI_ANIM_BAR_COUNT - 1],
          "中间主条包络高于两侧");

    /* 暂停态: 全部落回最小静止高度 */
    ui_anim_bars_compute(42, false, 80, h);
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        CHECK(h[i] == UI_ANIM_BAR_MIN_H, "暂停态返回最小静止高度");
    }

    /* 音频包络调制: 低电平峰值应不高于高电平 */
    uint16_t h_lo[UI_ANIM_BAR_COUNT], h_hi[UI_ANIM_BAR_COUNT];
    ui_anim_bars_compute(10, true, 10, h_lo);
    ui_anim_bars_compute(10, true, 100, h_hi);
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        CHECK(h_lo[i] <= h_hi[i], "低音量包络振幅 <= 高音量包络");
    }
}

static void test_static_and_approach(void)
{
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        uint16_t s = ui_anim_bars_static_h(i);
        CHECK(s >= UI_ANIM_BAR_MIN_H && s <= UI_ANIM_BAR_MAX_H, "静态高度在范围内");
    }
    CHECK(ui_anim_bars_static_h(-1) == UI_ANIM_BAR_MIN_H, "越界下标兜底");
    CHECK(ui_anim_bars_static_h(99) == UI_ANIM_BAR_MIN_H, "越界下标兜底");

    /* 平滑收敛 */
    uint16_t cur[UI_ANIM_BAR_COUNT];
    uint16_t tgt[UI_ANIM_BAR_COUNT];
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        cur[i] = ui_anim_bars_static_h(i);
        tgt[i] = UI_ANIM_BAR_MIN_H;
    }
    int steps = 0;
    while (ui_anim_bars_approach(cur, tgt, 20) && steps < 20) steps++;
    CHECK(steps > 0 && steps <= 10, "应在数步内平滑落回");
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        CHECK(cur[i] == UI_ANIM_BAR_MIN_H, "收敛到目标高度");
    }
    CHECK(!ui_anim_bars_approach(cur, tgt, 20), "已收敛后返回 false");

    /* 空指针防御 */
    ui_anim_bars_compute(0, true, 0, NULL);
    CHECK(!ui_anim_bars_approach(NULL, tgt, 8), "NULL 防御");
}

int main(void)
{
    int n = 0;
    printf("test_ui_anim_math:\n");
    printf("  范围与律动\n"); test_bars_range_and_motion(); n++;
    printf("  静态与收敛\n"); test_static_and_approach();   n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
