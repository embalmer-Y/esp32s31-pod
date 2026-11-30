/*
 * ui_page_list.c —— 三歌单共用的极简播放列表页(UI_SUB_LIST, 设计稿 §2.3)
 *
 * 三个入口(每日推荐 / 热门歌曲 / 我喜欢的音乐)完全共用本页一份 LVGL 实例(省内部 RAM),
 * 仅切换 viewed_source 与各自记忆的滚动位置 s_saved_scroll_y[3]。
 *
 * 布局(460×460 圆屏, R_safe = 218):
 *   - 顶栏遮罩(0, 0, 460×64) + 居中标题(130, 26, 200×27) + 发丝线(140, 62, 180×1)
 *   - 垂直滚动列表 s_list(0, 66, 460×260), 复用 7 个行控件(高 62px, 可视 4.2 行)
 *   - 骨架屏 / 空态 / 错误态 / 暂不可用态居中覆盖层(80, 150, 300×90)
 *   - 底栏发丝线(80, 326, 300×1)
 *   - 底栏歌曲名可点热区(90, 332, 280×36): 显示当前正在播放的歌, 点击进单曲播放页
 *   - 底栏三按键(ui_bar): 上一首 / 播放暂停 / 下一首, 与单曲页坐标 100% 重合
 *
 * 跨歌单解耦: 列表行高亮仅在 viewed_source == player.source && row_idx == player.index 时点亮;
 * 底栏始终显示 player.title / player.artist(不受当前浏览哪个歌单影响)。
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_bar.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define TOP_MASK_H       64
#define TITLE_X          130
#define TITLE_Y          26
#define TITLE_W          200
#define LINE_H           27

#define LIST_Y           66
#define LIST_H           260
#define ROWS             7
#define ROW_X            72
#define ROW_W            316
#define ROW_H            62
#define ROWS_Y_BASE      4
#define ROWS_Y_LOADING   34

#define ICON_ROW_PX      20
#define ICON_BAR_PX      16
#define ARTIST_W_FULL    214
#define ARTIST_W_TAG     152

#if UI_CFG_LIST_TITLE_TOP
#define SONG_X           90
#define SONG_Y           332
#define SONG_W           280
#define SONG_H           36
#define BAR_Y_OFFSET     0
#else
#define SONG_X           110
#define SONG_Y           392
#define SONG_W           240
#define SONG_H           36
#define BAR_Y_OFFSET     (-40)
#endif

typedef struct {
    lv_obj_t *obj;
    lv_obj_t *num;
    lv_obj_t *bars;
    lv_obj_t *name;
    lv_obj_t *artist;
    lv_obj_t *time;
    lv_obj_t *tag;
    int       idx;          /* 当前绑定的歌曲序号; -1 = 未绑定 */
    bool      cur;
    bool      paused;
    bool      unplayable;
    uint32_t  c_name_color;
    uint32_t  c_artist_color;
    bool      c_tag_hidden;
} row_t;

static lv_obj_t   *s_title;
static lv_obj_t   *s_list;
static lv_obj_t   *s_spacer;
static lv_obj_t   *s_load_hint;
static lv_obj_t   *s_skel[3];
static lv_obj_t   *s_msg;
static lv_obj_t   *s_btn_song;
static lv_obj_t   *s_bar_icon;
static lv_obj_t   *s_bar_title;
static lv_obj_t   *s_bar_chev;
static ui_bar_t    s_bar;
static row_t       s_rows[ROWS];

static ui_source_t s_cur_src = UI_SRC_LIKED;
static int32_t     s_saved_scroll_y[UI_SRC_COUNT];

static char        c_title[48];
static char        c_load_hint[48];
static char        c_msg[96];
static char        c_bar_title[144];
static uint32_t    c_bar_title_color = 0xFFFFFFFFu;
static bool        c_bar_active;
static bool        c_bar_paused = true;
static bool        c_load_hint_on;
static bool        c_skel_on;
static bool        c_msg_hidden = true;
static uint32_t    c_count = 0xFFFFFFFFu;
static uint32_t    c_row_tick;

static lv_obj_t *make_line_label(lv_obj_t *parent, uint32_t color, int x, int y, int w, int h)
{
    lv_obj_t *lb = ui_util_label(parent, color, "");
    lv_obj_set_pos(lb, x, y);
    lv_obj_set_size(lb, w, h);
    lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_DOTS);
    return lb;
}

static void row_clicked(lv_event_t *e)
{
    if (ui_nav_suppress_click()) return;
    row_t *r = (row_t *)lv_event_get_user_data(e);
    if (r == NULL || r->idx < 0 || r->unplayable) return;
    ui_ctl_play_ex(s_cur_src, r->idx);
}

static void song_bar_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (ui_nav_suppress_click()) return;
    const ui_model_t *m = ui_model();
    if (m->player.state != UI_PLAYER_IDLE || m->player.song_id != 0) {
        ui_nav_open_player();
    }
}

static void make_row(int i)
{
    row_t *r = &s_rows[i];
    memset(r, 0, sizeof(*r));
    r->idx = -1;
    r->c_name_color = 0xFFFFFFFFu;
    r->c_artist_color = 0xFFFFFFFFu;
    r->c_tag_hidden = true;

    lv_obj_t *row = lv_button_create(s_list);
    r->obj = row;
    lv_obj_set_size(row, ROW_W, ROW_H);
    lv_obj_set_pos(row, ROW_X, ROWS_Y_BASE);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_MC_ROW_PRESS), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_event_cb(row, row_clicked, LV_EVENT_CLICKED, r);

    r->num = make_line_label(row, UI_MC_NUM, 6, 21, 26, 18);
    lv_obj_set_style_text_font(r->num, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(r->num, LV_TEXT_ALIGN_CENTER, 0);

    r->bars = ui_util_icon_create(row, ICON_ROW_PX, 9, 21, UI_ICON_BARS, UI_MC_PRIMARY, UI_MC_BG);
    lv_obj_set_hidden(r->bars, true);

    r->name = make_line_label(row, UI_MC_TEXT, 38, 6, ARTIST_W_FULL, LINE_H);
    r->artist = make_line_label(row, UI_MC_TEXT2, 38, 33, ARTIST_W_FULL, LINE_H);

    r->time = make_line_label(row, UI_MC_NUM, 256, 11, 54, 18);
    lv_obj_set_style_text_font(r->time, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(r->time, LV_TEXT_ALIGN_RIGHT, 0);

    r->tag = make_line_label(row, UI_MC_TEXT3, 248, 33, 62, LINE_H);
    lv_obj_set_style_text_align(r->tag, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(r->tag, "不可播");
    lv_obj_set_hidden(r->tag, true);

    lv_obj_t *sep = lv_obj_create(row);
    ui_util_set_inert(sep);
    ui_util_plain_obj(sep);
    lv_obj_set_size(sep, 272, 1);
    lv_obj_set_pos(sep, 38, ROW_H - 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(UI_MC_ROW_SEP), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);

    lv_obj_set_hidden(row, true);
}

static void row_state(row_t *r, bool cur, bool paused, bool unplayable, bool force)
{
    if (force || cur != r->cur) {
        lv_obj_set_hidden(r->num, cur);
        lv_obj_set_hidden(r->bars, !cur);
    }
    if (cur && (force || cur != r->cur || paused != r->paused)) {
        ui_util_icon_redraw(r->bars, ICON_ROW_PX, UI_ICON_BARS,
                            paused ? UI_MC_PAUSED : UI_MC_PRIMARY, UI_MC_BG);
    }
    if (force || unplayable != r->unplayable) {
        lv_obj_set_width(r->artist, unplayable ? ARTIST_W_TAG : ARTIST_W_FULL);
    }
    ui_util_set_hidden_if_changed(r->tag, &r->c_tag_hidden, !unplayable);
    uint32_t name_color = unplayable ? UI_MC_TEXT3
                                     : (cur && !paused ? UI_MC_PRIMARY : UI_MC_TEXT);
    ui_util_set_text_color_if_changed(r->name, &r->c_name_color, name_color);
    ui_util_set_text_color_if_changed(r->artist, &r->c_artist_color,
                                      unplayable ? UI_MC_TEXT3 : UI_MC_TEXT2);
    r->cur = cur;
    r->paused = paused;
    r->unplayable = unplayable;
}

static void rebind(bool refetch)
{
    const ui_model_t *m = ui_model();
    const ui_lib_t *lib = &m->libs[s_cur_src];
    int rows_y = c_load_hint_on ? ROWS_Y_LOADING : ROWS_Y_BASE;

    int32_t sy = lv_obj_get_scroll_y(s_list);
    int first = (int)((sy - rows_y) / ROW_H) - 1;
    if (first < 0) first = 0;

    bool cur_match_src = (m->player.state != UI_PLAYER_IDLE &&
                          m->player.source == s_cur_src &&
                          m->player.index >= 0);
    bool paused = (m->player.state == UI_PLAYER_PAUSED);

    for (int i = 0; i < ROWS; i++) {
        row_t *r = &s_rows[i];
        int idx = first + i;
        bool moved = (idx != r->idx);
        if (moved) {
            if ((uint32_t)idx >= lib->count) {
                r->idx = -1;
                lv_obj_set_hidden(r->obj, true);
                continue;
            }
            r->idx = idx;
            lv_obj_set_pos(r->obj, ROW_X, rows_y + idx * ROW_H);
            lv_obj_set_hidden(r->obj, false);
        }
        if ((uint32_t)idx >= lib->count) continue;

        bool is_cur = cur_match_src && (idx == m->player.index);
        ui_lib_row_t d;
        if ((moved || refetch) && ui_ctl_lib_row_ex(s_cur_src, idx, &d) && d.valid) {
            if (moved) {
                char t[16];
                snprintf(t, sizeof(t), "%d", idx + 1);
                lv_label_set_text(r->num, t);
                lv_label_set_text(r->name, d.name);
                lv_label_set_text(r->artist, d.artist);
                ui_text_time(t, sizeof(t), d.duration_ms);
                lv_label_set_text(r->time, t);
            }
            row_state(r, is_cur, paused, d.unplayable, moved);
        } else if (moved) {
            lv_label_set_text(r->num, "");
            lv_label_set_text(r->name, "…");
            lv_label_set_text(r->artist, "");
            lv_label_set_text(r->time, "");
            row_state(r, false, false, false, true);
        } else {
            row_state(r, is_cur, paused, r->unplayable, false);
        }
    }
}

static void scroll_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    rebind(false);
}

static void invalidate_rows(void)
{
    for (int i = 0; i < ROWS; i++) {
        s_rows[i].idx = -1;
        lv_obj_set_hidden(s_rows[i].obj, true);
    }
}

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;

    /* ---- 垂直滚动列表 ---- */
    s_list = lv_obj_create(root);
    lv_obj_set_pos(s_list, 0, LIST_Y);
    lv_obj_set_size(s_list, 460, LIST_H);
    ui_util_plain_obj(s_list);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_list, scroll_cb, LV_EVENT_SCROLL, NULL);

    s_spacer = lv_obj_create(s_list);
    ui_util_set_inert(s_spacer);
    ui_util_plain_obj(s_spacer);
    lv_obj_set_pos(s_spacer, 0, 0);
    lv_obj_set_size(s_spacer, 1, LIST_H);

    s_load_hint = ui_util_label(s_list, UI_MC_TEXT2, "");
    lv_obj_set_pos(s_load_hint, ROW_X, 4);
    lv_obj_set_size(s_load_hint, ROW_W, 28);
    lv_obj_set_style_text_align(s_load_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_hidden(s_load_hint, true);

    for (int i = 0; i < ROWS; i++) make_row(i);

    /* ---- 顶栏遮罩 + 标题 + 发丝线(后建, 盖住滚上去的行) ---- */
    lv_obj_t *patch = lv_obj_create(root);
    ui_util_set_inert(patch);
    ui_util_plain_obj(patch);
    lv_obj_set_pos(patch, 0, 0);
    lv_obj_set_size(patch, 460, TOP_MASK_H);
    lv_obj_set_style_bg_color(patch, lv_color_hex(UI_MC_BG), 0);
    lv_obj_set_style_bg_opa(patch, LV_OPA_COVER, 0);

    s_title = make_line_label(root, UI_MC_TEXT, TITLE_X, TITLE_Y, TITLE_W, LINE_H);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *top_line = lv_obj_create(root);
    ui_util_set_inert(top_line);
    ui_util_plain_obj(top_line);
    lv_obj_set_pos(top_line, 140, 62);
    lv_obj_set_size(top_line, 180, 1);
    lv_obj_set_style_bg_color(top_line, lv_color_hex(UI_MC_LINE), 0);
    lv_obj_set_style_bg_opa(top_line, LV_OPA_COVER, 0);

    /* ---- 骨架屏与状态文案覆盖层(居中安全区) ---- */
    static const int skel_w[3] = { 200, 150, 180 };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_obj_create(root);
        ui_util_set_inert(b);
        lv_obj_set_size(b, skel_w[i], 14);
        lv_obj_set_pos(b, (460 - skel_w[i]) / 2, 154 + i * 28);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_MC_CARD), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 7, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_hidden(b, true);
        s_skel[i] = b;
    }

    s_msg = ui_util_label(root, UI_MC_TEXT2, "");
    lv_obj_set_pos(s_msg, 80, 168);
    lv_obj_set_width(s_msg, 300);
    lv_label_set_long_mode(s_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_hidden(s_msg, true);

    /* ---- 底栏分隔线 ---- */
    lv_obj_t *bot_line = lv_obj_create(root);
    ui_util_set_inert(bot_line);
    ui_util_plain_obj(bot_line);
    lv_obj_set_pos(bot_line, 80, 326);
    lv_obj_set_size(bot_line, 300, 1);
    lv_obj_set_style_bg_color(bot_line, lv_color_hex(UI_MC_BAR_LINE), 0);
    lv_obj_set_style_bg_opa(bot_line, LV_OPA_COVER, 0);

    /* ---- 底栏歌曲名热区(点此进入单曲播放页) ---- */
    s_btn_song = lv_button_create(root);
    lv_obj_set_pos(s_btn_song, SONG_X, SONG_Y);
    lv_obj_set_size(s_btn_song, SONG_W, SONG_H);
    lv_obj_set_style_radius(s_btn_song, SONG_H / 2, 0);
    lv_obj_set_style_bg_opa(s_btn_song, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(s_btn_song, lv_color_hex(UI_MC_ROW_PRESS), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_btn_song, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_btn_song, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_song, 0, 0);
    lv_obj_set_style_pad_all(s_btn_song, 0, 0);
    lv_obj_add_event_cb(s_btn_song, song_bar_clicked, LV_EVENT_CLICKED, NULL);

    s_bar_icon = ui_util_icon_create(s_btn_song, ICON_BAR_PX, 12, 10,
                                     UI_ICON_BARS, UI_MC_PRIMARY, UI_MC_BG);
    lv_obj_set_hidden(s_bar_icon, true);

    s_bar_title = make_line_label(s_btn_song, UI_MC_TEXT3, 34, 5, SONG_W - 66, LINE_H);
    lv_obj_set_style_text_align(s_bar_title, LV_TEXT_ALIGN_CENTER, 0);

    s_bar_chev = ui_util_icon_create(s_btn_song, ICON_BAR_PX, SONG_W - 26, 10,
                                     UI_ICON_CHEVRON_R, UI_MC_NUM, UI_MC_BG);
    lv_obj_set_hidden(s_bar_chev, true);

    /* ---- 底部三枚播放控制键(与单曲页共用 ui_bar) ---- */
    ui_bar_create(&s_bar, root, BAR_Y_OFFSET);
}

static void on_enter(void)
{
    s_cur_src = ui_nav_source();
    invalidate_rows();
    c_count = 0xFFFFFFFFu;
    lv_obj_scroll_to_y(s_list, s_saved_scroll_y[s_cur_src], LV_ANIM_OFF);
}

static void on_leave(void)
{
    if ((unsigned)s_cur_src < UI_SRC_COUNT) {
        s_saved_scroll_y[s_cur_src] = lv_obj_get_scroll_y(s_list);
    }
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    s_cur_src = ui_nav_source();
    const ui_lib_t *lib = &m->libs[s_cur_src];

    /* ---- 顶栏标题 ---- */
    ui_util_set_text_if_changed(s_title, c_title, sizeof(c_title), ui_source_title(s_cur_src));

    /* ---- 载入进度轻提示(仅 LOADING 且已有部分歌时显示) ---- */
    bool show_load_hint = (lib->state == UI_LIB_LOADING && lib->count > 0);
    if (show_load_hint != c_load_hint_on) {
        c_load_hint_on = show_load_hint;
        lv_obj_set_hidden(s_load_hint, !show_load_hint);
        invalidate_rows();
        c_count = 0xFFFFFFFFu;
    }
    if (show_load_hint) {
        char hint[48];
        if (lib->total > 0) {
            snprintf(hint, sizeof(hint), "载入中 %" PRIu32 " / %" PRIu32 " 首",
                     lib->count, lib->total);
        } else {
            snprintf(hint, sizeof(hint), "载入中 %" PRIu32 " 首…", lib->count);
        }
        ui_util_set_text_if_changed(s_load_hint, c_load_hint, sizeof(c_load_hint), hint);
    }

    /* ---- 骨架屏 / 空态 / 错误态 / 暂不可用态 ---- */
    bool skel = (lib->state == UI_LIB_LOADING && lib->count == 0);
    if (skel != c_skel_on) {
        c_skel_on = skel;
        for (int i = 0; i < 3; i++) lv_obj_set_hidden(s_skel[i], !skel);
    }

    const char *msg = "";
    if (lib->state == UI_LIB_UNAVAILABLE) {
        msg = "该模块暂不可用";
    } else if (lib->state == UI_LIB_ERROR) {
        msg = "载入失败，稍后自动重试";
    } else if (lib->state == UI_LIB_EMPTY) {
        msg = (s_cur_src == UI_SRC_LIKED) ? "还没有喜欢的歌曲" : "暂无歌曲";
    } else if (lib->state == UI_LIB_NONE) {
        msg = "请先登录网易云音乐";
    }
    ui_util_set_text_if_changed(s_msg, c_msg, sizeof(c_msg), msg);
    ui_util_set_hidden_if_changed(s_msg, &c_msg_hidden, msg[0] == 0);

    /* ---- 行滚动与复用 ---- */
    if (lib->count != c_count) {
        if (lib->count < c_count) {
            invalidate_rows();
        }
        c_count = lib->count;
        int rows_y = c_load_hint_on ? ROWS_Y_LOADING : ROWS_Y_BASE;
        int32_t h = rows_y + (int32_t)lib->count * ROW_H + 16;
        if (h < LIST_H) h = LIST_H;
        lv_obj_set_height(s_spacer, h);
    }
    bool refetch = (lv_tick_elaps(c_row_tick) > 1000u);
    if (refetch) c_row_tick = lv_tick_get();
    rebind(refetch);

    /* ---- 底栏歌曲名热区(始终显示当前播放歌, 与当前浏览歌单解耦) ---- */
    bool active = (m->player.state != UI_PLAYER_IDLE || m->player.song_id != 0);
    bool paused = (m->player.state == UI_PLAYER_PAUSED);
    if (active != c_bar_active) {
        c_bar_active = active;
        lv_obj_set_hidden(s_bar_icon, !active);
        lv_obj_set_hidden(s_bar_chev, !active);
        lv_obj_set_style_text_align(s_bar_title,
                                    active ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
        if (active) {
            c_bar_paused = !paused;     /* 强制刷新音柱颜色 */
        }
    }
    if (active) {
        char tbuf[80];
        char abuf[56];
        char line[144];
        ui_text_cut(tbuf, sizeof(tbuf), m->player.title, 18);
        ui_text_cut(abuf, sizeof(abuf), m->player.artist, 12);
        if (tbuf[0] != 0 && abuf[0] != 0) {
            snprintf(line, sizeof(line), "%s · %s", tbuf, abuf);
        } else if (tbuf[0] != 0) {
            snprintf(line, sizeof(line), "%s", tbuf);
        } else {
            snprintf(line, sizeof(line), "正在加载…");
        }
        ui_util_set_text_if_changed(s_bar_title, c_bar_title, sizeof(c_bar_title), line);
        ui_util_set_text_color_if_changed(s_bar_title, &c_bar_title_color, UI_MC_TEXT);
        if (paused != c_bar_paused) {
            c_bar_paused = paused;
            ui_util_icon_redraw(s_bar_icon, ICON_BAR_PX, UI_ICON_BARS,
                                paused ? UI_MC_PAUSED : UI_MC_PRIMARY, UI_MC_BG);
        }
    } else {
        ui_util_set_text_if_changed(s_bar_title, c_bar_title, sizeof(c_bar_title), "未在播放");
        ui_util_set_text_color_if_changed(s_bar_title, &c_bar_title_color, UI_MC_TEXT3);
    }

    /* ---- 底部三按键 ---- */
    ui_bar_refresh(&s_bar, m->player.state);
}

const ui_sub_ops_t ui_sub_list = {
    .create = create,
    .refresh = refresh,
    .on_enter = on_enter,
    .on_leave = on_leave,
};
