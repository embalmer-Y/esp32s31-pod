/*
 * ui_page_list.c —— 三歌单共用的播放列表页(UI_SUB_LIST, 第五轮: 460×460 方屏通栏重排)
 *
 * 三个入口(每日推荐 / 热门歌曲 / 我喜欢的音乐)完全共用本页一份 LVGL 实例(省内部 RAM),
 * 仅切换 viewed_source 与各自记忆的滚动位置 s_saved_scroll_y[3]。
 *
 * 第五轮方屏几何(去掉一切按圆计算的行宽与首行内缩; 不使用 clip_corner):
 *   - 顶栏(0, 0, 460×54): 标题通栏 (16, 16, 428×27) + 发丝线 (12, 53, 436×1) + 10px 渐变遮罩。
 *   - 列表视口 s_list(0, 54, 460×286): 到 y=340 为止(2026-12-01 按用户意见"按键离列表太近"从 352 上提);
 *     视口最后 16px 上盖一条渐变(y=324 实 → 340 全透), 滚出去的行渐隐而不是被一条线齐刷刷切断。
 *     首行仅留普通 8px 上边距(静止在屏幕 y=62..130)。
 *   - 列表行: 通栏宽 436(x=12..448), 高 68, 行内文字/序号/时长均距行边 >= 16px(歌名/歌手宽 306px);
 *     正在播放行带深红底色 + 1px 描边 + 左侧红条 + 24×24 音柱。
 *   - 底栏: 页面底色从 y=340 铺到底(没有分隔线), 三键(复用 ui_bar)的中心在 y=408 —— 离列表 37px 以上。
 *   - 进单曲页规则不变(§12.8): 点正在播放(或暂停)的那一行进单曲页, 点其它行起播那一首。
 *
 * 保留既有行为: 滚动位置记忆、骨架屏 / 空 / 出错 / 暂不可用四种覆盖态、跨源高亮解耦。
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_bar.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define TOP_MASK_H       54
#define TOP_FADE_H       10
#define TITLE_Y          16
#define LINE_H           27

#define LIST_Y           TOP_MASK_H
#define BOT_MASK_Y       340                        /* 底栏从这儿开始(ui_bar 的键在 y=377 以下) */
#define LIST_H           (BOT_MASK_Y - LIST_Y)      /* 286: y=54..340 */
#define BOT_MASK_H       (UI_SCREEN_H - BOT_MASK_Y)
#define BOT_FADE_H       16                         /* 列表最后 16px 的渐隐条 */

#define ROWS             7
#define ROW_H            68
#define ROW_X            UI_CONTENT_X           /* 12 */
#define ROW_W            UI_CONTENT_W           /* 436 */
#define ROWS_Y_BASE      8                      /* 普通上边距(首行静止在屏幕 y=62..130) */
#define ROWS_Y_LOADING   40

#define ICON_ROW_PX      24                     /* 列表内正在播放音柱 24×24 */

typedef struct {
    lv_obj_t *obj;
    lv_obj_t *accent;       /* 正在播放行左侧 4×28 品牌红竖条 */
    lv_obj_t *num;
    lv_obj_t *bars;
    lv_obj_t *name;
    lv_obj_t *artist;
    lv_obj_t *time;
    lv_obj_t *tag;
    lv_obj_t *sep;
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
static ui_bar_t    s_bar;
static row_t       s_rows[ROWS];

static int32_t     s_artist_w_full;
static int32_t     s_artist_w_tag;
static lv_grad_dsc_t s_top_fade;
static lv_grad_dsc_t s_bot_fade;

static ui_source_t s_cur_src = UI_SRC_LIKED;
static int32_t     s_saved_scroll_y[UI_SRC_COUNT];

static char        c_title[48];
static char        c_load_hint[48];
static char        c_msg[96];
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
    /* 这一行就是正在播放(或暂停)的那首: 再点它进单曲页(§12.8) */
    const ui_model_t *m = ui_model();
    if (m->player.state != UI_PLAYER_IDLE && m->player.source == s_cur_src && m->player.index == r->idx) {
        ui_nav_open_player();
        return;
    }
    ui_ctl_play_ex(s_cur_src, r->idx);
}

static void make_row(int i)
{
    row_t *r = &s_rows[i];
    memset(r, 0, sizeof(*r));
    r->idx = -1;
    r->c_name_color = 0xFFFFFFFFu;
    r->c_artist_color = 0xFFFFFFFFu;
    r->c_tag_hidden = true;

    /* 固定 1px 描边宽度、切换描边透明度, 避免播放态切换时行内文字 1px 抖动;
     * 行内子坐标原点 = (ROW_X + 1, row_y + 1), 可用内宽 inner_w = ROW_W - 2 = 434 */
    lv_obj_t *row = lv_button_create(s_list);
    r->obj = row;
    lv_obj_set_size(row, ROW_W, ROW_H);
    lv_obj_set_pos(row, ROW_X, ROWS_Y_BASE);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_MC_ROW_CUR_BG), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_MC_ROW_PRESS), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(UI_MC_ROW_CUR_BDR), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(row, row_clicked, LV_EVENT_CLICKED, r);

    const int inner_w = ROW_W - 2;      /* 434 */
    const int inner_h = ROW_H - 2;      /* 66 */

    /* 正在播放行左侧红条(距行左外边 8px, 屏幕 x=20) */
    r->accent = lv_obj_create(row);
    ui_util_set_inert(r->accent);
    ui_util_plain_obj(r->accent);
    lv_obj_set_pos(r->accent, 7, (inner_h - 28) / 2);
    lv_obj_set_size(r->accent, 4, 28);
    lv_obj_set_style_radius(r->accent, 2, 0);
    lv_obj_set_style_bg_color(r->accent, lv_color_hex(UI_MC_PRIMARY), 0);
    lv_obj_set_style_bg_opa(r->accent, LV_OPA_COVER, 0);
    lv_obj_set_hidden(r->accent, true);

    /* 序号 / 音柱: 距行左外边 16px / 18px (>= 16px) */
    r->num = make_line_label(row, UI_MC_NUM, 15, 24, 28, 18);
    lv_obj_set_style_text_font(r->num, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(r->num, LV_TEXT_ALIGN_CENTER, 0);

    r->bars = ui_util_icon_create(row, ICON_ROW_PX, 17, (inner_h - ICON_ROW_PX) / 2,
                                  UI_ICON_BARS, UI_MC_PRIMARY, UI_MC_ROW_CUR_BG);
    lv_obj_set_hidden(r->bars, true);

    /* 时长右沿距行右外边 16px (inner_x=367..419 -> 行内 368..420, 屏幕 380..432) */
    int time_w = 52;
    int time_x = inner_w - 15 - time_w;             /* 367 */
    int text_x = 53;                                /* 行内 54, 屏幕 66 */
    s_artist_w_full = time_x - text_x - 8;          /* 306 -> 屏幕 x=66..372 (< 386 音量条) */
    s_artist_w_tag  = s_artist_w_full - 64;         /* 242 */

    r->name = make_line_label(row, UI_MC_TEXT, text_x, 7, s_artist_w_full, LINE_H);
    r->artist = make_line_label(row, UI_MC_TEXT2, text_x, 35, s_artist_w_full, LINE_H);

    r->time = make_line_label(row, UI_MC_NUM, time_x, 12, time_w, 18);
    lv_obj_set_style_text_font(r->time, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(r->time, LV_TEXT_ALIGN_RIGHT, 0);

    r->tag = make_line_label(row, UI_MC_TEXT3, inner_w - 15 - 62, 35, 62, LINE_H);
    lv_obj_set_style_text_align(r->tag, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(r->tag, "不可播");
    lv_obj_set_hidden(r->tag, true);

    r->sep = lv_obj_create(row);
    ui_util_set_inert(r->sep);
    ui_util_plain_obj(r->sep);
    lv_obj_set_size(r->sep, inner_w, 1);
    lv_obj_set_pos(r->sep, 0, inner_h - 1);
    lv_obj_set_style_bg_color(r->sep, lv_color_hex(UI_MC_ROW_SEP), 0);
    lv_obj_set_style_bg_opa(r->sep, LV_OPA_COVER, 0);

    lv_obj_set_hidden(row, true);
}

static void row_state(row_t *r, bool cur, bool paused, bool unplayable, bool force)
{
    if (force || cur != r->cur) {
        lv_obj_set_hidden(r->num, cur);
        lv_obj_set_hidden(r->bars, !cur);
        lv_obj_set_hidden(r->accent, !cur);
        lv_obj_set_hidden(r->sep, cur);
        /* 正在播放行: 深红底色 + 1px 描边 */
        lv_obj_set_style_bg_opa(r->obj, cur ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_opa(r->obj, cur ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    if (cur && (force || cur != r->cur || paused != r->paused)) {
        ui_util_icon_redraw(r->bars, ICON_ROW_PX, UI_ICON_BARS,
                            paused ? UI_MC_PAUSED : UI_MC_PRIMARY, UI_MC_ROW_CUR_BG);
        lv_obj_set_style_bg_color(r->accent,
                                  lv_color_hex(paused ? UI_MC_PAUSED : UI_MC_PRIMARY), 0);
    }
    if (force || unplayable != r->unplayable) {
        lv_obj_set_width(r->artist, unplayable ? s_artist_w_tag : s_artist_w_full);
    }
    ui_util_set_hidden_if_changed(r->tag, &r->c_tag_hidden, !unplayable);
    uint32_t name_color = unplayable ? UI_MC_TEXT3
                                     : (cur ? UI_MC_PRIMARY : UI_MC_TEXT);
    ui_util_set_text_color_if_changed(r->name, &r->c_name_color, name_color);
    ui_util_set_text_color_if_changed(r->artist, &r->c_artist_color,
                                      unplayable ? UI_MC_TEXT3 : (cur ? UI_MC_ROSE_LO : UI_MC_TEXT2));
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

    /* ---- 垂直滚动列表(横向铺满 460, 不使用 clip_corner) ---- */
    s_list = lv_obj_create(root);
    lv_obj_set_pos(s_list, 0, LIST_Y);
    lv_obj_set_size(s_list, UI_SCREEN_W, LIST_H);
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
    lv_obj_set_pos(s_load_hint, UI_TEXT_MARGIN, 8);
    lv_obj_set_size(s_load_hint, UI_TEXT_FULL_W, 28);
    lv_obj_set_style_text_align(s_load_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_hidden(s_load_hint, true);

    for (int i = 0; i < ROWS; i++) make_row(i);

    /* ---- 顶栏不透明遮罩 + 上实下透渐变条 + 标题 + 通栏发丝线(盖在列表上方) ---- */
    lv_obj_t *top_mask = lv_obj_create(root);
    ui_util_set_inert(top_mask);
    ui_util_plain_obj(top_mask);
    lv_obj_set_pos(top_mask, 0, 0);
    lv_obj_set_size(top_mask, UI_SCREEN_W, TOP_MASK_H);
    lv_obj_set_style_bg_color(top_mask, lv_color_hex(UI_MC_BG), 0);
    lv_obj_set_style_bg_opa(top_mask, LV_OPA_COVER, 0);

    lv_obj_t *fade = lv_obj_create(root);
    ui_util_set_inert(fade);
    ui_util_plain_obj(fade);
    lv_obj_set_pos(fade, 0, TOP_MASK_H);
    lv_obj_set_size(fade, UI_SCREEN_W, TOP_FADE_H);
    memset(&s_top_fade, 0, sizeof(s_top_fade));
    s_top_fade.dir = LV_GRAD_DIR_VER;
    s_top_fade.stops_count = 2;
    s_top_fade.stops[0].color = lv_color_hex(UI_MC_BG);
    s_top_fade.stops[0].opa = LV_OPA_COVER;
    s_top_fade.stops[0].frac = 0;
    s_top_fade.stops[1].color = lv_color_hex(UI_MC_BG);
    s_top_fade.stops[1].opa = LV_OPA_TRANSP;
    s_top_fade.stops[1].frac = 255;
    lv_obj_set_style_bg_grad(fade, &s_top_fade, 0);
    lv_obj_set_style_bg_opa(fade, LV_OPA_COVER, 0);

    s_title = make_line_label(root, UI_MC_TEXT, UI_TEXT_MARGIN, TITLE_Y, UI_TEXT_FULL_W, LINE_H);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *top_line = lv_obj_create(root);
    ui_util_set_inert(top_line);
    ui_util_plain_obj(top_line);
    lv_obj_set_pos(top_line, UI_CONTENT_X, TOP_MASK_H - 1);
    lv_obj_set_size(top_line, UI_CONTENT_W, 1);
    lv_obj_set_style_bg_color(top_line, lv_color_hex(UI_MC_LINE), 0);
    lv_obj_set_style_bg_opa(top_line, LV_OPA_COVER, 0);

    /* ---- 骨架屏与状态文案覆盖层 ---- */
    static const int skel_pct[3] = { 70, 52, 64 };
    for (int i = 0; i < 3; i++) {
        int sy = 148 + i * 32;
        int32_t bw = (UI_CONTENT_W * skel_pct[i]) / 100;
        lv_obj_t *b = lv_obj_create(root);
        ui_util_set_inert(b);
        lv_obj_set_size(b, bw, 16);
        lv_obj_set_pos(b, UI_SCREEN_CX - bw / 2, sy);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_MC_CARD), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_hidden(b, true);
        s_skel[i] = b;
    }

    s_msg = ui_util_label(root, UI_MC_TEXT2, "");
    lv_obj_set_pos(s_msg, UI_TEXT_MARGIN, 164);
    lv_obj_set_width(s_msg, UI_TEXT_FULL_W);
    lv_label_set_long_mode(s_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_hidden(s_msg, true);

    /* ---- 底栏: 页面底色从 BOT_MASK_Y 铺到底(盖在列表下方, 滚出的行在底下隐去), 上面不画分隔线;
     *      列表最后 16px 另盖一条上透下实的渐变, 行是渐隐着进入底栏的(2026-12-01: 用户说按键离列表太近) ---- */
    lv_obj_t *bot_mask = lv_obj_create(root);
    ui_util_set_inert(bot_mask);
    ui_util_plain_obj(bot_mask);
    lv_obj_set_pos(bot_mask, 0, BOT_MASK_Y);
    lv_obj_set_size(bot_mask, UI_SCREEN_W, BOT_MASK_H);
    lv_obj_set_style_bg_color(bot_mask, lv_color_hex(UI_MC_BG), 0);
    lv_obj_set_style_bg_opa(bot_mask, LV_OPA_COVER, 0);

    lv_obj_t *bot_fade = lv_obj_create(root);
    ui_util_set_inert(bot_fade);
    ui_util_plain_obj(bot_fade);
    lv_obj_set_pos(bot_fade, 0, BOT_MASK_Y - BOT_FADE_H);
    lv_obj_set_size(bot_fade, UI_SCREEN_W, BOT_FADE_H);
    memset(&s_bot_fade, 0, sizeof(s_bot_fade));
    s_bot_fade.dir = LV_GRAD_DIR_VER;
    s_bot_fade.stops_count = 2;
    s_bot_fade.stops[0].color = lv_color_hex(UI_MC_BG);
    s_bot_fade.stops[0].opa = LV_OPA_TRANSP;
    s_bot_fade.stops[0].frac = 0;
    s_bot_fade.stops[1].color = lv_color_hex(UI_MC_BG);
    s_bot_fade.stops[1].opa = LV_OPA_COVER;
    s_bot_fade.stops[1].frac = 255;
    lv_obj_set_style_bg_grad(bot_fade, &s_bot_fade, 0);
    lv_obj_set_style_bg_opa(bot_fade, LV_OPA_COVER, 0);

    /* ---- 底部三枚播放控制键(与单曲页共用 ui_bar) ---- */
    ui_bar_create(&s_bar, root, 0);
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
        msg = (m->login.state == UI_LOGIN_LOGGED_IN) ? "歌单准备中…" : "请先登录网易云音乐";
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

    /* ---- 底部三按键 ---- */
    ui_bar_refresh(&s_bar, m->player.state);
}

const ui_sub_ops_t ui_sub_list = {
    .create = create,
    .refresh = refresh,
    .on_enter = on_enter,
    .on_leave = on_leave,
};
