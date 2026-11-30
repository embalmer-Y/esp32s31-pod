/*
 * ui_gesture.c —— 左滑返回手势判定状态机(纯 C, 不依赖 LVGL; 说明见 ui_gesture.h)
 */
#include <stddef.h>
#include <string.h>

#include "ui_gesture.h"

static int iabs_val(int v)
{
    return v < 0 ? -v : v;
}

ui_gesture_cfg_t ui_gesture_default_cfg(void)
{
    ui_gesture_cfg_t c;
    c.dir = UI_BACK_SWIPE_DIR;
    c.edge_only = (UI_BACK_EDGE_ONLY != 0);
    c.edge_px = UI_BACK_EDGE_PX;
    c.screen_w = UI_GEST_SCREEN_W;
    c.excl_y0 = 1;
    c.excl_y1 = 0;      /* 默认无排除带 */
    return c;
}

void ui_gesture_init(ui_gesture_t *g, const ui_gesture_cfg_t *cfg)
{
    if (g == NULL) return;
    memset(g, 0, sizeof(*g));
    g->cfg = (cfg != NULL) ? *cfg : ui_gesture_default_cfg();
    g->state = UI_GEST_IDLE;
}

void ui_gesture_reset(ui_gesture_t *g)
{
    if (g == NULL) return;
    g->state = UI_GEST_IDLE;
    g->x0 = 0;
    g->y0 = 0;
    g->t0 = 0;
    g->last_x = 0;
    g->last_y = 0;
    g->last_t = 0;
    g->peak_along = 0;
    g->samples = 0;
    g->suppress_click = false;
}

void ui_gesture_set_exclude_y(ui_gesture_t *g, int y0, int y1)
{
    if (g == NULL) return;
    g->cfg.excl_y0 = y0;
    g->cfg.excl_y1 = y1;
}

bool ui_gesture_should_suppress_click(const ui_gesture_t *g)
{
    return g != NULL && g->suppress_click;
}

ui_gest_event_t ui_gesture_feed(ui_gesture_t *g, bool pressed, int x, int y, uint32_t now_ms)
{
    if (g == NULL) return UI_GEST_EVENT_NONE;
    int dir = (g->cfg.dir >= 0) ? 1 : -1;

    if (pressed) {
        if (g->state == UI_GEST_IDLE) {
            /* 新一次触摸开始: 清除上一次的点击抑制 */
            g->suppress_click = false;
            g->x0 = x;
            g->y0 = y;
            g->t0 = now_ms;
            g->last_x = x;
            g->last_y = y;
            g->last_t = now_ms;
            g->peak_along = 0;
            g->samples = 1;

            /* 排除 Y 区域检查 */
            if (g->cfg.excl_y0 <= g->cfg.excl_y1 &&
                y >= g->cfg.excl_y0 && y <= g->cfg.excl_y1) {
                g->state = UI_GEST_IGNORED;
                return UI_GEST_EVENT_NONE;
            }
            /* 边缘起滑检查(开启时) */
            if (g->cfg.edge_only) {
                int w = g->cfg.screen_w > 0 ? g->cfg.screen_w : UI_GEST_SCREEN_W;
                int edge = g->cfg.edge_px > 0 ? g->cfg.edge_px : UI_BACK_EDGE_PX;
                if (dir < 0) {
                    if (x < w - edge) {
                        g->state = UI_GEST_IGNORED;
                        return UI_GEST_EVENT_NONE;
                    }
                } else {
                    if (x > edge) {
                        g->state = UI_GEST_IGNORED;
                        return UI_GEST_EVENT_NONE;
                    }
                }
            }
            g->state = UI_GEST_MAYBE;
            return UI_GEST_EVENT_NONE;
        }

        /* 按住持续跟踪 */
        g->samples++;
        g->last_x = x;
        g->last_y = y;
        g->last_t = now_ms;

        int dx = x - g->x0;
        int dy = y - g->y0;
        int adx = iabs_val(dx);
        int ady = iabs_val(dy);
        int along = dx * dir;

        if (g->state == UI_GEST_MAYBE) {
            if (adx < UI_GEST_LOCK_PX && ady < UI_GEST_LOCK_PX) {
                return UI_GEST_EVENT_NONE;
            }
            /* 优先保护列表垂直滚动: |dy| >= 18 且 |dy| >= 0.8*|dx| */
            if (ady >= UI_GEST_LOCK_PX && ady * 10 >= adx * 8) {
                g->state = UI_GEST_VERT;
            } else if (along >= UI_GEST_LOCK_PX && along >= ady * 2) {
                g->state = UI_GEST_HORIZ;
                g->peak_along = along;
                g->suppress_click = true;
            } else {
                g->state = UI_GEST_IGNORED;
            }
        } else if (g->state == UI_GEST_HORIZ) {
            if (along > g->peak_along) {
                g->peak_along = along;
            }
            if (ady > UI_GEST_MAX_VERT_PX) {
                g->state = UI_GEST_IGNORED;
            }
        }
        return UI_GEST_EVENT_NONE;
    }

    /* 松手判定(pressed == false) */
    if (g->state == UI_GEST_IDLE) {
        return UI_GEST_EVENT_NONE;
    }

    ui_gest_event_t ev = UI_GEST_EVENT_NONE;
    if (g->state == UI_GEST_HORIZ) {
        int dx = g->last_x - g->x0;
        int dy = g->last_y - g->y0;
        int ady = iabs_val(dy);
        int along = dx * dir;
        uint32_t dt = now_ms - g->t0;

        bool ok_samples = (g->samples >= 2);
        bool ok_no_back = (g->peak_along - along < UI_GEST_CANCEL_BACK_PX);
        bool ok_time    = (dt > 0u && dt <= (uint32_t)UI_GEST_MAX_TIME_MS);
        bool ok_angle   = (along > 0 && along * 2 >= ady * 3);
        bool ok_dist    = (along >= UI_GEST_DIST_MIN_PX);
        bool ok_fling   = (along >= UI_GEST_FLING_DIST_PX &&
                           (int64_t)along * 1000 >= (int64_t)UI_GEST_FLING_VEL_PXS * (int64_t)dt);

        if (ok_samples && ok_no_back && ok_time && ok_angle && (ok_dist || ok_fling)) {
            ev = UI_GEST_EVENT_BACK;
        }
    }

    /* 回到 IDLE; suppress_click 留到下次按下再清, 防止同一拍松手时误触 LV_EVENT_CLICKED */
    g->state = UI_GEST_IDLE;
    return ev;
}
