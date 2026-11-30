/*
 * ui_bar.h —— 列表页与单曲播放页共用的底部三按键控制栏(上一首 / 播放暂停 / 下一首)
 *
 * 两个页面复用完全相同的坐标与交互逻辑(设计稿 §2.3 / §2.4):
 *   - 上一首:   (130, 376) 48×48, 中心 (154, 400)
 *   - 播放暂停: (202, 372) 56×56, 中心 (230, 400)
 *   - 下一首:   (282, 376) 48×48, 中心 (306, 400)
 *   (当 UI_CFG_LIST_TITLE_TOP == 0 时支持通过 y_offset 整体上移, 保持一处配置)
 */
#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_obj_t *btn_prev;
    lv_obj_t *btn_toggle;
    lv_obj_t *btn_next;
    lv_obj_t *ico_toggle;
    bool      c_show_pause;     /* 变更检测: 当前主按钮图标是不是"暂停" */
} ui_bar_t;

/* 在 parent 下创建三按键控制栏(y_offset 默认传 0 即设计稿标准坐标 y=372/376) */
void ui_bar_create(ui_bar_t *bar, lv_obj_t *parent, int y_offset);

/* 按播放器状态刷新播放/暂停图标(有变更检测, 值不变不重画) */
void ui_bar_refresh(ui_bar_t *bar, ui_player_state_t state);

#ifdef __cplusplus
}
#endif
