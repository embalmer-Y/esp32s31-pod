/*
 * ui_page_home.c —— 极简推荐页(UI_SUB_HOME, 设计稿 §2.2)
 *
 * 布局(460×460 圆屏, R_safe = 218):
 *   - 顶部极简标题 "推荐"(150, 34, 160×27)
 *   - 居中纵向 3 张等宽无边框圆角卡片(316×82, r=20, gap=14, y=88/184/280):
 *       0: 每日推荐(UI_SRC_DAILY)     — 日历图标
 *       1: 热门歌曲(UI_SRC_HOT)       — 趋势三柱图标
 *       2: 我喜欢的音乐(UI_SRC_LIKED) — 暗红徽章 + 网易云红心
 *   - 底部极简留白(UI_CFG_HOME_MINI_BAR == 0, 默认不放播放控制栏)
 *
 * 点击任意卡片推入播放列表页(ui_nav_open_list(src)), 变更检测避免无变化重绘。
 */
#include <inttypes.h>
#include <stdio.h>

#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define TITLE_X        150
#define TITLE_Y        34
#define TITLE_W        160
#define TITLE_H        27

#define CARD_X         72
#define CARD_Y0        88
#define CARD_W         316
#define CARD_H         82
#define CARD_GAP       14
#define CARD_RADIUS    20

#define BADGE_X        16
#define BADGE_Y        19
#define BADGE_SZ       44
#define BADGE_ICO_PX   24
#define TEXT_X         74
#define TEXT_W         198
#define NAME_Y         14
#define SUB_Y          44
#define LINE_H         27
#define CHEV_X         282
#define CHEV_Y         31
#define CHEV_PX        20

typedef struct {
    ui_source_t src;
    ui_icon_t   icon;
    uint32_t    badge_bg;
    uint32_t    icon_fg;
} card_spec_t;

static const card_spec_t CARDS[UI_SRC_COUNT] = {
    { UI_SRC_DAILY, UI_ICON_CALENDAR, UI_MC_BADGE,    UI_MC_ICON    },
    { UI_SRC_HOT,   UI_ICON_TREND,    UI_MC_BADGE,    UI_MC_ICON    },
    { UI_SRC_LIKED, UI_ICON_HEART,    UI_MC_HEART_BG, UI_MC_PRIMARY },
};

static lv_obj_t *s_sub_lb[UI_SRC_COUNT];
static char      c_sub[UI_SRC_COUNT][48];

static void card_clicked(lv_event_t *e)
{
    if (ui_nav_suppress_click()) return;
    ui_source_t src = (ui_source_t)(intptr_t)lv_event_get_user_data(e);
    ui_nav_open_list(src);
}

static void format_sub(char *out, size_t cap, const ui_lib_t *lib)
{
    switch (lib->state) {
    case UI_LIB_READY: {
        uint32_t n = lib->total > 0 ? lib->total : lib->count;
        snprintf(out, cap, "%" PRIu32 " 首", n);
        break;
    }
    case UI_LIB_LOADING:
        if (lib->total > 0 && lib->count > 0) {
            snprintf(out, cap, "载入中 %" PRIu32 "/%" PRIu32 "…", lib->count, lib->total);
        } else {
            snprintf(out, cap, "载入中…");
        }
        break;
    case UI_LIB_EMPTY:
        snprintf(out, cap, "暂无歌曲");
        break;
    case UI_LIB_ERROR:
        snprintf(out, cap, "载入失败");
        break;
    case UI_LIB_UNAVAILABLE:
        snprintf(out, cap, "暂不可用");
        break;
    case UI_LIB_NONE:
    default:
        snprintf(out, cap, "点击浏览");
        break;
    }
}

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;

    lv_obj_t *title = ui_util_label(root, UI_MC_TEXT, "推荐");
    lv_obj_set_pos(title, TITLE_X, TITLE_Y);
    lv_obj_set_size(title, TITLE_W, TITLE_H);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    for (int i = 0; i < UI_SRC_COUNT; i++) {
        const card_spec_t *sp = &CARDS[i];
        int cy = CARD_Y0 + i * (CARD_H + CARD_GAP);

        lv_obj_t *card = lv_button_create(root);
        lv_obj_set_pos(card, CARD_X, cy);
        lv_obj_set_size(card, CARD_W, CARD_H);
        lv_obj_set_style_radius(card, CARD_RADIUS, 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(UI_MC_CARD), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(UI_MC_PRESS), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_add_event_cb(card, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)sp->src);

        /* 左侧圆底徽章 + 24×24 图标 */
        lv_obj_t *badge = lv_obj_create(card);
        ui_util_set_inert(badge);
        lv_obj_set_pos(badge, BADGE_X, BADGE_Y);
        lv_obj_set_size(badge, BADGE_SZ, BADGE_SZ);
        lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(sp->badge_bg), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_set_style_shadow_width(badge, 0, 0);
        lv_obj_set_style_pad_all(badge, 0, 0);
        int ipad = (BADGE_SZ - BADGE_ICO_PX) / 2;
        (void)ui_util_icon_create(badge, BADGE_ICO_PX, ipad, ipad,
                                  sp->icon, sp->icon_fg, sp->badge_bg);

        /* 主标题 */
        lv_obj_t *name = ui_util_label(card, UI_MC_TEXT, ui_source_title(sp->src));
        lv_obj_set_pos(name, TEXT_X, NAME_Y);
        lv_obj_set_size(name, TEXT_W, LINE_H);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

        /* 副文案(首数 / 载入中 / 暂不可用) */
        lv_obj_t *sub = ui_util_label(card, UI_MC_TEXT2, "");
        lv_obj_set_pos(sub, TEXT_X, SUB_Y);
        lv_obj_set_size(sub, TEXT_W, LINE_H);
        lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);
        s_sub_lb[i] = sub;
        c_sub[i][0] = 0;

        /* 右侧细折箭头 › */
        (void)ui_util_icon_create(card, CHEV_PX, CHEV_X, CHEV_Y,
                                  UI_ICON_CHEVRON_R, UI_MC_CHEVRON, UI_MC_CARD);
    }
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    for (int i = 0; i < UI_SRC_COUNT; i++) {
        char buf[48];
        format_sub(buf, sizeof(buf), &m->libs[CARDS[i].src]);
        ui_util_set_text_if_changed(s_sub_lb[i], c_sub[i], sizeof(c_sub[i]), buf);
    }
}

const ui_sub_ops_t ui_sub_home = {
    .create = create,
    .refresh = refresh,
    .on_enter = NULL,
    .on_leave = NULL,
};
