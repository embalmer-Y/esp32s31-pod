/*
 * test_ui_gesture.c —— 左滑返回手势状态机回归(宿主, 自带 main)
 *
 * 覆盖 docs/界面设计方案-v1.md §6.3 全部 12 条用例, 外加边界测试(边缘模式、中途竖向漂移、
 * 32 位时间戳回绕、空指针防御)。
 */
#include <stdio.h>
#include <stdint.h>

#include "ui_gesture.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

typedef struct {
    int      x;
    int      y;
    uint32_t t;
} pt_t;

static ui_gest_event_t run_trace(ui_gesture_t *g, const pt_t *pts, int n, uint32_t up_t)
{
    for (int i = 0; i < n; i++) {
        ui_gest_event_t ev = ui_gesture_feed(g, true, pts[i].x, pts[i].y, pts[i].t);
        CHECK(ev == UI_GEST_EVENT_NONE, "按住期间不应提前触发返回");
    }
    return ui_gesture_feed(g, false, 0, 0, up_t);
}

/* 下面这 12 条用例是按"从右往左滑 = 返回"写的轨迹: 配置里显式把方向定成 -1, 与默认宏无关
 * (默认宏 2026-11-30 按用户的决定改成了 +1 = 从左往右滑; 镜像的那一组在 test_mirror 里) */
static ui_gesture_cfg_t left_cfg(void)
{
    ui_gesture_cfg_t c = ui_gesture_default_cfg();
    c.dir = -1;
    return c;
}

static void init_left(ui_gesture_t *g)
{
    ui_gesture_cfg_t c = left_cfg();
    ui_gesture_init(g, &c);
}

static void test_12_cases(void)
{
    ui_gesture_t g;
    init_left(&g);

    /* #1 正常中速左滑 */
    {
        const pt_t pts[] = { {300, 230, 0}, {240, 234, 100}, {190, 238, 220} };
        ui_gest_event_t ev = run_trace(&g, pts, 3, 220);
        CHECK(ev == UI_GEST_EVENT_BACK, "#1 正常中速左滑应返回 BACK");
        CHECK(ui_gesture_should_suppress_click(&g), "#1 应置 suppress_click=true");
    }

    /* #2 短距快甩左滑(along=60, v=500px/s) */
    {
        const pt_t pts[] = { {280, 230, 0}, {220, 232, 120} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 120);
        CHECK(ev == UI_GEST_EVENT_BACK, "#2 短距快甩左滑应返回 BACK");
    }

    /* #3 短距慢拖(along=60, v=150px/s) */
    {
        const pt_t pts[] = { {280, 230, 0}, {220, 232, 400} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 400);
        CHECK(ev == UI_GEST_EVENT_NONE, "#3 短距慢拖应返回 NONE");
    }

    /* #4 列表垂直滚动 */
    {
        const pt_t pts[] = { {230, 300, 0}, {220, 250, 80}, {205, 160, 200} };
        ui_gest_event_t ev = run_trace(&g, pts, 3, 200);
        CHECK(ev == UI_GEST_EVENT_NONE, "#4 列表垂直滚动应锁 VERT 返回 NONE");
        CHECK(!ui_gesture_should_suppress_click(&g), "#4 垂直滚动不应置横向点击抑制");
    }

    /* #5 45° 斜向滚动 */
    {
        const pt_t pts[] = { {300, 300, 0}, {220, 220, 180} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 180);
        CHECK(ev == UI_GEST_EVENT_NONE, "#5 45度斜滑应锁 VERT 返回 NONE");
    }

    /* #6 先竖滚再横拐 */
    {
        const pt_t pts[] = { {230, 280, 0}, {230, 250, 60}, {100, 250, 200} };
        ui_gest_event_t ev = run_trace(&g, pts, 3, 200);
        CHECK(ev == UI_GEST_EVENT_NONE, "#6 先竖滚再横拐应保持 VERT 返回 NONE");
    }

    /* #7 反方向右滑(DIR=-1 返回 NONE; DIR=+1 返回 BACK) */
    {
        const pt_t pts[] = { {140, 230, 0}, {260, 230, 180} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 180);
        CHECK(ev == UI_GEST_EVENT_NONE, "#7 DIR=-1 反方向右滑应返回 NONE");

        ui_gesture_cfg_t rcfg = ui_gesture_default_cfg();
        rcfg.dir = +1;
        ui_gesture_t gr;
        ui_gesture_init(&gr, &rcfg);
        ev = run_trace(&gr, pts, 2, 180);
        CHECK(ev == UI_GEST_EVENT_BACK, "#7 DIR=+1 右滑应返回 BACK");
    }

    /* #8 滑出后反悔拉回(回拉 50 >= 30) */
    {
        const pt_t pts[] = { {300, 230, 0}, {180, 230, 120}, {230, 230, 260} };
        ui_gest_event_t ev = run_trace(&g, pts, 3, 260);
        CHECK(ev == UI_GEST_EVENT_NONE, "#8 反悔回拉应返回 NONE");
        CHECK(ui_gesture_should_suppress_click(&g), "#8 曾锁 HORIZ, 松手仍应抑制点击");
    }

    /* #9 轻点微抖 */
    {
        const pt_t pts[] = { {230, 230, 0}, {224, 234, 60} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 60);
        CHECK(ev == UI_GEST_EVENT_NONE, "#9 轻点微抖应返回 NONE");
        CHECK(!ui_gesture_should_suppress_click(&g), "#9 轻点微抖 suppress_click 应为 false");
    }

    /* #10 超时慢拖(dt > 800) */
    {
        const pt_t pts[] = { {300, 230, 0}, {180, 230, 950} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 950);
        CHECK(ev == UI_GEST_EVENT_NONE, "#10 超时慢拖应返回 NONE");
    }

    /* #11 单点无移动直接松手 */
    {
        const pt_t pts[] = { {300, 230, 0} };
        ui_gest_event_t ev = run_trace(&g, pts, 1, 50);
        CHECK(ev == UI_GEST_EVENT_NONE, "#11 单点直接松手应返回 NONE");
        CHECK(!ui_gesture_should_suppress_click(&g), "#11 单点不应抑制点击");
    }

    /* #12 排除 Y 区域起滑 */
    {
        ui_gesture_set_exclude_y(&g, 360, 440);
        const pt_t pts[] = { {300, 400, 0}, {160, 400, 150} };
        ui_gest_event_t ev = run_trace(&g, pts, 2, 150);
        CHECK(ev == UI_GEST_EVENT_NONE, "#12 排除带内起滑应返回 NONE");
        ui_gesture_set_exclude_y(&g, 1, 0);
    }
}

static void test_extra_boundaries(void)
{
    /* 中途大幅垂直漂移(|dy| > 90)取消 */
    ui_gesture_t g;
    init_left(&g);
    const pt_t drift[] = { {320, 200, 0}, {260, 205, 80}, {180, 300, 200} };
    CHECK(run_trace(&g, drift, 3, 200) == UI_GEST_EVENT_NONE, "横向锁后垂直漂移 >90 应取消");

    /* 边缘起滑模式(DIR=-1 时仅右侧 100px 起手有效) */
    ui_gesture_cfg_t cfg = left_cfg();
    cfg.edge_only = true;
    cfg.edge_px = 100;
    cfg.screen_w = 460;
    ui_gesture_init(&g, &cfg);
    const pt_t mid[] = { {300, 230, 0}, {180, 230, 150} };
    const pt_t edge[] = { {400, 230, 0}, {280, 230, 150} };
    CHECK(run_trace(&g, mid, 2, 150) == UI_GEST_EVENT_NONE, "边缘模式中间起滑应忽略");
    CHECK(run_trace(&g, edge, 2, 150) == UI_GEST_EVENT_BACK, "边缘模式右侧起滑应触发 BACK");

    /* 32 位时间戳回绕 */
    init_left(&g);
    const pt_t wrap[] = { {300, 230, 0xFFFFFFA0u}, {180, 230, 0x00000040u} };
    CHECK(run_trace(&g, wrap, 2, 0x00000040u) == UI_GEST_EVENT_BACK, "时间戳回绕应正常判定");

    /* 镜像: 用默认配置(从左往右滑 = 返回) */
    ui_gesture_t gd;
    ui_gesture_init(&gd, NULL);
    CHECK(gd.cfg.dir > 0, "默认方向: 从左往右滑 = 返回(用户 2026-11-30 定)");
    const pt_t right[] = { {140, 230, 0}, {260, 230, 180} };
    const pt_t left[] = { {300, 230, 0}, {180, 230, 180} };
    CHECK(run_trace(&gd, right, 2, 180) == UI_GEST_EVENT_BACK, "默认方向: 从左往右滑返回 BACK");
    CHECK(ui_gesture_should_suppress_click(&gd), "默认方向: 返回的那一次触摸抑制点击");
    CHECK(run_trace(&gd, left, 2, 180) == UI_GEST_EVENT_NONE, "默认方向: 从右往左滑不返回");

    /* 空指针防御 */
    ui_gesture_init(NULL, NULL);
    ui_gesture_reset(NULL);
    ui_gesture_set_exclude_y(NULL, 0, 100);
    CHECK(ui_gesture_feed(NULL, true, 0, 0, 0) == UI_GEST_EVENT_NONE, "空指针 feed 安全");
    CHECK(!ui_gesture_should_suppress_click(NULL), "空指针 suppress 安全");
}

int main(void)
{
    int n = 0;
    printf("test_ui_gesture:\n");
    printf("  12条设计用例\n"); test_12_cases();       n++;
    printf("  边界与防御\n");   test_extra_boundaries(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
