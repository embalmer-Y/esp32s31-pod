/*
 * ui_bar.c —— 列表页与单曲页共用的底部三按键控制栏(排布与尺寸见 ui_bar.h)
 */
#include <string.h>

#include "ui_bar.h"
#include "ui_pages_internal.h"
#include "ui_img_icons.h"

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

/* 圆形按钮的公共外观: 无边框无阴影, 按压时换成 press 底色 */
static lv_obj_t *make_circle_btn(lv_obj_t *parent, int cx, int cy, int size,
                                 uint32_t bg, uint32_t press, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, cx - size / 2, cy - size / 2);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(press), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static lv_obj_t *make_side_btn(lv_obj_t *parent, int cx, int cy, const lv_image_dsc_t *icon,
                               lv_event_cb_t cb)
{
    /* 平时透明, 按下才显出一圈淡底(UI_MC_BG 与页面底色一致, 所以常态看不到圆) */
    lv_obj_t *btn = make_circle_btn(parent, cx, cy, UI_BAR_SIDE_SZ, UI_MC_BG, UI_MC_ROW_PRESS, cb);
    lv_obj_t *img = ui_util_img_create(btn, icon, UI_MC_ICON, 0, 0);
    lv_obj_center(img);
    return btn;
}

void ui_bar_create(ui_bar_t *bar, lv_obj_t *parent, int y_offset)
{
    if (bar == NULL || parent == NULL) return;
    memset(bar, 0, sizeof(*bar));

    int cy = UI_BAR_CY + y_offset;

    bar->btn_prev = make_side_btn(parent, UI_BAR_SIDE_CX, cy, &ui_img_skip_back, prev_clicked);
    bar->btn_next = make_side_btn(parent, UI_SCREEN_W - UI_BAR_SIDE_CX, cy, &ui_img_skip_forward,
                                  next_clicked);

    lv_obj_t *btn = make_circle_btn(parent, UI_SCREEN_CX, cy, UI_BAR_MAIN_SZ,
                                    UI_MC_PRIMARY, UI_MC_PRIMARY_P, toggle_clicked);
    bar->ico_toggle = ui_util_img_create(btn, &ui_img_play, UI_MC_WHITE, 0, 0);
    lv_obj_center(bar->ico_toggle);
    bar->btn_toggle = btn;
    bar->c_show_pause = false;
}

void ui_bar_refresh(ui_bar_t *bar, ui_player_state_t state)
{
    if (bar == NULL || bar->ico_toggle == NULL) return;
    bool show_pause = (state == UI_PLAYER_PLAYING);
    if (show_pause == bar->c_show_pause) return;
    bar->c_show_pause = show_pause;
    ui_util_img_set_src(bar->ico_toggle, show_pause ? &ui_img_pause : &ui_img_play);
}
