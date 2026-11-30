/*
 * ui_bar.c —— 列表页与单曲页共用的底部三按键控制栏(说明见 ui_bar.h)
 */
#include <string.h>

#include "ui_bar.h"
#include "ui_pages_internal.h"

#define BAR_SIDE_SZ      48
#define BAR_MAIN_SZ      56
#define BAR_SIDE_ICO_PX  24
#define BAR_MAIN_ICO_PX  26
#define BAR_PREV_X       130
#define BAR_MAIN_X       202
#define BAR_NEXT_X       282
#define BAR_SIDE_Y       376
#define BAR_MAIN_Y       372

static void prev_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (ui_nav_suppress_click()) return;
    ui_ctl_prev();
}

static void toggle_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (ui_nav_suppress_click()) return;
    const ui_model_t *m = ui_model();
    /* 空闲态在列表页直接点播放: 若当前浏览的歌单已有歌, 直接从第 0 首起播 */
    if (m->player.state == UI_PLAYER_IDLE && ui_nav_current() == UI_SUB_LIST) {
        ui_source_t src = ui_nav_source();
        if (src < UI_SRC_COUNT && m->libs[src].count > 0) {
            ui_ctl_play_ex(src, 0);
            return;
        }
    }
    ui_ctl_toggle();
}

static void next_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (ui_nav_suppress_click()) return;
    ui_ctl_next();
}

static lv_obj_t *make_side_btn(lv_obj_t *parent, int x, int y, ui_icon_t icon, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, BAR_SIDE_SZ, BAR_SIDE_SZ);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_MC_PRESS), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    int pad = (BAR_SIDE_SZ - BAR_SIDE_ICO_PX) / 2;
    (void)ui_util_icon_create(btn, BAR_SIDE_ICO_PX, pad, pad, icon, UI_MC_ICON, UI_MC_BG);
    return btn;
}

void ui_bar_create(ui_bar_t *bar, lv_obj_t *parent, int y_offset)
{
    if (bar == NULL || parent == NULL) return;
    memset(bar, 0, sizeof(*bar));

    bar->btn_prev = make_side_btn(parent, BAR_PREV_X, BAR_SIDE_Y + y_offset,
                                  UI_ICON_PREV, prev_clicked);
    bar->btn_next = make_side_btn(parent, BAR_NEXT_X, BAR_SIDE_Y + y_offset,
                                  UI_ICON_NEXT, next_clicked);

    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, BAR_MAIN_X, BAR_MAIN_Y + y_offset);
    lv_obj_set_size(btn, BAR_MAIN_SZ, BAR_MAIN_SZ);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_MC_PRIMARY), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_MC_PRIMARY_P), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, toggle_clicked, LV_EVENT_CLICKED, NULL);

    int mpad = (BAR_MAIN_SZ - BAR_MAIN_ICO_PX) / 2;
    bar->ico_toggle = ui_util_icon_create(btn, BAR_MAIN_ICO_PX, mpad, mpad,
                                          UI_ICON_PLAY, UI_MC_WHITE, UI_MC_PRIMARY);
    bar->btn_toggle = btn;
    bar->c_show_pause = false;
}

void ui_bar_refresh(ui_bar_t *bar, ui_player_state_t state)
{
    if (bar == NULL || bar->ico_toggle == NULL) return;
    bool show_pause = (state == UI_PLAYER_PLAYING);
    if (show_pause == bar->c_show_pause) return;
    bar->c_show_pause = show_pause;
    ui_util_icon_redraw(bar->ico_toggle, BAR_MAIN_ICO_PX,
                        show_pause ? UI_ICON_PAUSE : UI_ICON_PLAY,
                        UI_MC_WHITE, UI_MC_PRIMARY);
}
