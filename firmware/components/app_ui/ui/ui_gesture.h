/*
 * ui_gesture.h —— 左滑返回手势判定状态机(纯 C, 不依赖 LVGL, 宿主可测)
 *
 * 规则依据 docs/界面设计方案-v1.md §6(方向按用户 2026-11-30 的决定取"从左往右滑"):
 *   - 单次触摸依次喂入 (pressed, x, y, now_ms), 松手时决定是否触发 UI_GEST_EVENT_BACK;
 *   - 方向锁定时优先保护列表垂直滚动(|dy| >= 0.8|dx| 锁 VERT, 本次触摸永不误退);
 *   - 一旦锁定横向返回(HORIZ), 置 suppress_click = true, 供点击回调忽略松手误触;
 *   - 滑动方向与是否仅边缘起滑收口为两处配置宏, 后续可一行切换。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 可配置常量(对应设计稿 §9 问题 2) ---- */
/* +1 = 手指从左往右滑 = 返回(用户 2026-11-30 定: 与手机上的习惯一致; 最初的原话是"左滑", 已改); -1 = 从右往左滑 = 返回 */
#define UI_BACK_SWIPE_DIR        (+1)
/* 0 = 全屏任意处起滑有效(圆屏 2 寸默认); 1 = 仅起滑边缘 UI_BACK_EDGE_PX 内有效 */
#define UI_BACK_EDGE_ONLY        (0)
#define UI_BACK_EDGE_PX          (100)
#define UI_GEST_SCREEN_W         (460)

/* ---- 判定阈值(纯整数运算, 对应设计稿 §6.2) ---- */
#define UI_GEST_LOCK_PX          (18)     /* 方向锁定死区 */
#define UI_GEST_DIST_MIN_PX      (90)     /* 常规滑动最小距离 */
#define UI_GEST_FLING_DIST_PX    (55)     /* 快速甩动最小距离 */
#define UI_GEST_FLING_VEL_PXS    (380)    /* 快速甩动最小平均速度(px/s) */
#define UI_GEST_MAX_VERT_PX      (90)     /* 横向锁定后允许的最大垂直漂移 */
#define UI_GEST_CANCEL_BACK_PX   (30)     /* 反悔回拉阈值 */
#define UI_GEST_MAX_TIME_MS      (800)    /* 单次滑动最长耗时(ms) */

typedef enum {
    UI_GEST_IDLE = 0,
    UI_GEST_MAYBE,
    UI_GEST_VERT,
    UI_GEST_HORIZ,
    UI_GEST_IGNORED,
} ui_gest_state_t;

typedef enum {
    UI_GEST_EVENT_NONE = 0,
    UI_GEST_EVENT_BACK,
} ui_gest_event_t;

typedef struct {
    int  dir;           /* -1 = 左滑返回, +1 = 右滑返回 */
    bool edge_only;     /* true = 仅起滑边缘 edge_px 内起手 */
    int  edge_px;       /* 边缘宽度(px) */
    int  screen_w;      /* 屏宽(px) */
    int  excl_y0;       /* 排除 Y 区域起(含); excl_y0 > excl_y1 表示无排除带 */
    int  excl_y1;       /* 排除 Y 区域止(含) */
} ui_gesture_cfg_t;

typedef struct {
    ui_gesture_cfg_t cfg;
    ui_gest_state_t  state;
    int              x0;
    int              y0;
    uint32_t         t0;
    int              last_x;
    int              last_y;
    uint32_t         last_t;
    int              peak_along;
    int              samples;
    bool             suppress_click;
} ui_gesture_t;

/* 返回按默认宏填充的配置 */
ui_gesture_cfg_t ui_gesture_default_cfg(void);

/* 初始化状态机; cfg 为 NULL 时使用默认配置 */
void ui_gesture_init(ui_gesture_t *g, const ui_gesture_cfg_t *cfg);

/* 复位当前手势与误触抑制标志(保留 cfg, 切页或熄屏时调用) */
void ui_gesture_reset(ui_gesture_t *g);

/* 设置排除 Y 区域(闭区间 [y0, y1]); 传 y0 > y1 取消排除 */
void ui_gesture_set_exclude_y(ui_gesture_t *g, int y0, int y1);

/* 喂入一拍触摸状态; pressed=false 时忽略 x/y, 按最近按下点与 now_ms 判定 */
ui_gest_event_t ui_gesture_feed(ui_gesture_t *g, bool pressed, int x, int y, uint32_t now_ms);

/* 当前/刚结束的这次触摸是否已锁横向, 应抑制点击回调(下次按下时清零) */
bool ui_gesture_should_suppress_click(const ui_gesture_t *g);

#ifdef __cplusplus
}
#endif
