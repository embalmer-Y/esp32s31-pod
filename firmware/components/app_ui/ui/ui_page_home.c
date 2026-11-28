/*
 * ui_page_home.c —— 主页(DESIGN.md §3.2 ③): "我喜欢的音乐"列表 + 迷你播放条 + 提示
 *
 *   标题"网易云音乐"(固定在顶上) / 可滚动的列表: 歌单名、首数和昵称、"播放全部"按钮、
 *   一行行歌(序号 / 歌名 / 歌手 / 时长) / 正在播的时候底部浮出迷你播放条(图标、歌名、
 *   下一首、播放暂停) / 提示(2 秒自动消失)。
 *
 * 圆屏(460×460, 可见范围是直径 460 的圆)带来的取舍(2026-11-28 实现时定, DESIGN.md §3.2 ③ 已记):
 *   - 设计图是方屏: 顶部的状态行(设置、电量)放在圆的尖角上, 放不下 —— 电量、设置菜单归 M4;
 *   - 歌单封面归 M4, 这里先不放占位块; 歌单头跟着列表一起滚走, 不占固定的高度;
 *   - 迷你条是一个 260×52 的胶囊, 底边在 y=428: 再往下 / 再宽就出圆了。歌名只放得下几个字;
 *   - 一屏只露出 6 行左右, 行控件建 8 个循环用(DESIGN.md 说"一屏再多几行");
 *   - 正在播放的那行: 歌名变红 + 左边换成音柱图标。音柱不做动画 —— 这块屏任何一次重画都是
 *     整屏 423KB 走 QSPI, 持续动画太贵(DESIGN.md §3.3 的约定);
 *   - 歌名、歌手都用 18px 字库(设计说辅助信息 14px): 中文歌手名要一张 14px 的全字库, 还没生成;
 *     时长、序号以外的数字用 LVGL 自带的 14px 西文字体。
 *
 * 行控件复用: 8 个行对象放在可滚动容器里, 按滚动位置把它们挪到"现在露出来的那几个序号"上,
 * 换了序号才重新取数据、改文字(全帧刷新的屏上, 改一次文字就是重画一次整屏)。
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"
#include "ui_icons.h"

#define ROW_H          64
#define ROW_W          320
#define ROW_X          70              /* (460 − 320) / 2: 行内容居中; 右端到 x=384, 列表下沿(y≈400)处圆的可视半宽约 155 */
#define ROWS           8               /* 复用的行数: 一屏最多露出 6 行多一点 */
#define ROWS_Y         124             /* 列表内容坐标里第一行的位置(歌单头之后) */
#define LIST_Y         54
#define LIST_H_FULL    372             /* 没有迷你条: 列表到 y=426 */
#define LIST_H_BAR     310             /* 有迷你条: 列表到 y=364 */
#define BAR_W          260
#define BAR_H          52
#define BAR_X          100
#define BAR_Y          376             /* 底边在 y=428 */
#define BTN_PX         44
#define TOAST_W        320
#define TOAST_H        44
#define TOAST_X        70
#define TOAST_Y        314
#define TOAST_MS       2000
#define LINE_H         27              /* 18px 字库的行高 */
#define ICON_PX        20              /* 行里的音柱图标 */
#define BIGICON_PX     24              /* 迷你条按钮里的图标 */
#define NAME_W         176
#define NAME_W_TAG     124             /* 带"不可播"标记时歌名让出位置 */
#define NICK_CHARS     9               /* 歌单头上昵称最多显示几个字 */
#define TIME_W         56

typedef struct {
    lv_obj_t *obj;
    lv_obj_t *num;          /* 序号 */
    lv_obj_t *bars;         /* 正在播放: 音柱图标(画布), 替下序号 */
    lv_obj_t *name;
    lv_obj_t *artist;
    lv_obj_t *time;
    lv_obj_t *tag;          /* "不可播" */
    int       idx;          /* 这一栏现在绑的序号; -1 = 没绑 */
    bool      cur;          /* 上次画的时候是不是正在播放的那首 */
    bool      paused;       /* ……而且暂停着(图标用灰色) */
    bool      unplayable;
} row_t;

static lv_obj_t *s_list;
static lv_obj_t *s_spacer;              /* 撑出滚动范围用(高度 = 歌单头 + 行数 × 行高) */
static lv_obj_t *s_head_name;
static lv_obj_t *s_head_sub;
static lv_obj_t *s_btn_all;
static lv_obj_t *s_skel[3];             /* 骨架屏: 三块灰条 */
static lv_obj_t *s_msg;                 /* 载入失败 / 空歌单 */
static lv_obj_t *s_bar;
static lv_obj_t *s_bar_icon;            /* 画布: 音柱 */
static lv_obj_t *s_bar_title;
static lv_obj_t *s_bar_next;            /* 画布: 下一首 */
static lv_obj_t *s_bar_toggle;          /* 画布: 播放 / 暂停 */
static lv_obj_t *s_toast;
static lv_obj_t *s_toast_label;
static row_t s_rows[ROWS];

static char c_head_sub[96];
static char c_head_name[96];
static char c_bar_title[96];
static char c_msg[96];
static char c_toast[64];
static uint32_t c_count = 0xFFFFFFFFu;
static uint32_t c_toast_seq;
static bool c_bar_on;
static bool c_bar_paused = true;        /* 按钮上的图标现在画的是"播放"(暂停时才这么画) */
static bool c_toast_on;
static int32_t c_toast_at;
static bool c_skel_on;                  /* 这几个缓存记的是"控件现在是不是藏着", 初值要和建控件时一致 */
static bool c_msg_on;
static bool c_btn_all_on;
static int32_t c_row_tick;              /* 上次重新读可播性的时刻 */

/* ==================== 小工具 ==================== */

static uint16_t rgb565(uint32_t hex)
{
    return lv_color_to_u16(lv_color_hex(hex));
}

static void redraw_icon(lv_obj_t *canvas, int px, ui_icon_t icon, uint32_t fg, uint32_t bg)
{
    void *buf = lv_obj_get_user_data(canvas);
    if (buf == NULL) return;
    ui_icon_draw((uint16_t *)buf, px, icon, rgb565(fg), rgb565(bg));
    lv_obj_invalidate(canvas);
}

/* 建一个画布图标; 缓冲用 lv_malloc(落 PSRAM), 存在 user_data 里 */
static lv_obj_t *make_icon(lv_obj_t *parent, int px, int x, int y, ui_icon_t icon, uint32_t fg, uint32_t bg)
{
    lv_obj_t *c = lv_canvas_create(parent);
    ui_util_set_inert(c);
    lv_obj_set_size(c, px, px);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_radius(c, 0, 0);
    void *buf = lv_malloc((size_t)px * px * sizeof(uint16_t));
    if (buf != NULL) {
        lv_canvas_set_buffer(c, buf, px, px, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_user_data(c, buf);
        redraw_icon(c, px, icon, fg, bg);
    }
    return c;
}

/* 昵称截到 NICK_CHARS 个字(按 UTF-8 字符边界), 超了加省略号 */
static void nick_line(char *out, size_t cap, const char *nick)
{
    size_t used = 0;
    int chars = 0;
    bool cut = false;
    for (const char *q = nick; *q; ) {
        size_t len = 1;
        unsigned char b = (unsigned char)*q;
        if (b >= 0xF0) len = 4;
        else if (b >= 0xE0) len = 3;
        else if (b >= 0xC0) len = 2;
        if (q[len - 1] == 0) break;
        if (chars == NICK_CHARS || used + len + 4 >= cap) {
            cut = true;
            break;
        }
        memcpy(out + used, q, len);
        used += len;
        q += len;
        chars++;
    }
    if (cut) used += (size_t)snprintf(out + used, cap - used, "…");
    out[used] = 0;
}

/* "03:27" */
static void time_text(char *out, size_t cap, uint32_t ms)
{
    if (ms == 0) {
        snprintf(out, cap, "--:--");
        return;
    }
    uint32_t s = (ms + 999) / 1000;
    snprintf(out, cap, "%02" PRIu32 ":%02" PRIu32, s / 60, s % 60);
}

static void plain_obj(lv_obj_t *o)
{
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
}

/* 单行文字, 放不下就打省略号 */
static lv_obj_t *line_label(lv_obj_t *parent, uint32_t color, int x, int y, int w)
{
    lv_obj_t *lb = ui_util_label(parent, color, "");
    lv_obj_set_pos(lb, x, y);
    lv_obj_set_width(lb, w);
    lv_obj_set_height(lb, LINE_H);
    lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_DOTS);
    return lb;
}

/* ==================== 行 ==================== */

static void row_clicked(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_target_obj(e);
    ui_ctl_play((int)(intptr_t)lv_obj_get_user_data(row));
}

/* 每栏的变更检测缓存(跟着行控件走, 不跟歌走) */
static struct {
    uint32_t name_color;
    uint32_t artist_color;
    bool     tag_hidden;
} c_row[ROWS];

static void make_row(int i)
{
    row_t *r = &s_rows[i];
    r->idx = -1;
    lv_obj_t *row = lv_button_create(s_list);
    r->obj = row;
    lv_obj_set_size(row, ROW_W, ROW_H);
    lv_obj_set_pos(row, ROW_X, ROWS_Y);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_C_LINE), LV_STATE_PRESSED);   /* 按下整行高亮 */
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_event_cb(row, row_clicked, LV_EVENT_CLICKED, NULL);

    r->num = line_label(row, UI_C_TEXT2, 4, 21, 28);
    lv_obj_set_style_text_align(r->num, LV_TEXT_ALIGN_CENTER, 0);
    r->bars = make_icon(row, ICON_PX, 8, 22, UI_ICON_BARS, UI_C_PRIMARY, UI_C_BG);
    lv_obj_set_hidden(r->bars, true);
    r->name = line_label(row, UI_C_TEXT, 36, 6, NAME_W);
    r->time = line_label(row, UI_C_TEXT2, ROW_W - 6 - TIME_W, 10, TIME_W);
    lv_obj_set_style_text_font(r->time, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(r->time, LV_TEXT_ALIGN_RIGHT, 0);
    r->artist = line_label(row, UI_C_TEXT2, 36, 35, NAME_W);
    r->tag = line_label(row, UI_C_TEXT3, ROW_W - 6 - 72, 35, 72);
    lv_obj_set_style_text_align(r->tag, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(r->tag, "不可播");
    lv_obj_set_hidden(r->tag, true);
    c_row[i].tag_hidden = true;
    c_row[i].name_color = 0xFFFFFFFFu;
    c_row[i].artist_color = 0xFFFFFFFFu;

    lv_obj_t *sep = lv_obj_create(row);
    ui_util_set_inert(sep);
    lv_obj_set_size(sep, ROW_W - 40, 1);
    lv_obj_set_pos(sep, 20, ROW_H - 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(UI_C_LINE), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_pad_all(sep, 0, 0);

    lv_obj_set_hidden(row, true);
}

/* 画一行的"状态"(是不是正在播放的那首、暂停没有、能不能播): 值变了才动。
 * force = 这一栏刚换了序号, 不管值变没变全部重画一遍 */
static void row_state(row_t *r, bool cur, bool paused, bool unplayable, bool force)
{
    int i = (int)(r - s_rows);
    if (force || cur != r->cur) {
        lv_obj_set_hidden(r->num, cur);
        lv_obj_set_hidden(r->bars, !cur);
    }
    if (cur && (force || cur != r->cur || paused != r->paused)) {
        redraw_icon(r->bars, ICON_PX, UI_ICON_BARS, paused ? UI_C_TEXT2 : UI_C_PRIMARY, UI_C_BG);
    }
    if (force || unplayable != r->unplayable) {
        lv_obj_set_width(r->name, unplayable ? NAME_W_TAG : NAME_W);
        lv_obj_set_width(r->artist, unplayable ? NAME_W_TAG : NAME_W);
    }
    ui_util_set_hidden_if_changed(r->tag, &c_row[i].tag_hidden, !unplayable);
    uint32_t name_color = unplayable ? UI_C_TEXT3 : (cur && !paused ? UI_C_PRIMARY : UI_C_TEXT);
    ui_util_set_text_color_if_changed(r->name, &c_row[i].name_color, name_color);
    ui_util_set_text_color_if_changed(r->artist, &c_row[i].artist_color, unplayable ? UI_C_TEXT3 : UI_C_TEXT2);
    r->cur = cur;
    r->paused = paused;
    r->unplayable = unplayable;
}

/* 把 8 个行对象绑到"现在露出来的那几个序号"上。换了序号才取数据、改文字 */
static void rebind(bool refetch)
{
    const ui_model_t *m = ui_model();
    int32_t sy = lv_obj_get_scroll_y(s_list);
    int first = (int)(sy / ROW_H) - 1;
    if (first < 0) first = 0;
    bool cur_valid = (m->player_state != UI_PLAYER_IDLE && m->player_index >= 0);
    bool paused = (m->player_state == UI_PLAYER_PAUSED);
    for (int i = 0; i < ROWS; i++) {
        row_t *r = &s_rows[i];
        int idx = first + i;
        bool moved = (idx != r->idx);
        if (moved) {
            if ((uint32_t)idx >= m->lib_count) {
                /* 这个序号上还没有歌: 藏起来, 但不算"绑过"(idx 留 -1), 歌到了下一拍会重新绑 */
                r->idx = -1;
                lv_obj_set_hidden(r->obj, true);
                continue;
            }
            r->idx = idx;
            lv_obj_set_pos(r->obj, ROW_X, ROWS_Y + idx * ROW_H);
            lv_obj_set_user_data(r->obj, (void *)(intptr_t)idx);
            lv_obj_set_hidden(r->obj, false);
        }
        if ((uint32_t)idx >= m->lib_count) continue;

        ui_lib_row_t d;
        if ((moved || refetch) && ui_ctl_lib_row(idx, &d) && d.valid) {
            if (moved) {
                char t[16];
                snprintf(t, sizeof(t), "%d", idx + 1);
                lv_label_set_text(r->num, t);
                lv_label_set_text(r->name, d.name);
                lv_label_set_text(r->artist, d.artist);
                time_text(t, sizeof(t), d.duration_ms);
                lv_label_set_text(r->time, t);
            }
            row_state(r, cur_valid && idx == m->player_index, paused, d.unplayable, moved);
        } else if (moved) {
            /* 这个序号上暂时取不到歌(载入中数组刚换): 先放个占位, 下一拍再取 */
            lv_label_set_text(r->num, "");
            lv_label_set_text(r->name, "…");
            lv_label_set_text(r->artist, "");
            lv_label_set_text(r->time, "");
            row_state(r, false, false, false, true);
        } else {
            row_state(r, cur_valid && idx == m->player_index, paused, r->unplayable, false);
        }
    }
}

static void scroll_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    rebind(false);
}

/* ==================== 迷你条 / 提示 ==================== */

static void bar_toggle_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ctl_toggle();
}

static void bar_next_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ctl_next();
}

static void play_all_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ctl_play(0);
}

static const char *toast_text(ui_toast_t t)
{
    switch (t) {
    /* 中文句子用全角标点: 这个字库里半角逗号看着像一撇(2026-11-28 截屏核对) */
    case UI_TOAST_SKIP:     return "该歌曲暂时无法播放，已跳过";
    case UI_TOAST_NET:      return "网络出错，播放已停止";
    case UI_TOAST_ALL_SKIP: return "连着太多首都无法播放，已停止";
    case UI_TOAST_TRIAL:    return "这首歌只能试听片段";
    default:                return "";
    }
}

/* ==================== 页面接口 ==================== */

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;

    /* ---- 可滚动的列表(歌单头 + 行都在它的内容坐标里) ---- */
    s_list = lv_obj_create(root);
    lv_obj_set_pos(s_list, 0, LIST_Y);
    lv_obj_set_size(s_list, 460, LIST_H_FULL);
    plain_obj(s_list);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_list, scroll_cb, LV_EVENT_SCROLL, NULL);

    s_spacer = lv_obj_create(s_list);
    ui_util_set_inert(s_spacer);
    plain_obj(s_spacer);
    lv_obj_set_size(s_spacer, 1, ROWS_Y + 30);
    lv_obj_set_pos(s_spacer, 0, 0);

    s_head_name = ui_util_label(s_list, UI_C_TEXT, "我喜欢的音乐");
    lv_obj_set_pos(s_head_name, 0, 6);
    lv_obj_set_width(s_head_name, 460);
    lv_obj_set_style_text_align(s_head_name, LV_TEXT_ALIGN_CENTER, 0);

    s_head_sub = ui_util_label(s_list, UI_C_TEXT2, "");
    lv_obj_set_pos(s_head_sub, 0, 36);
    lv_obj_set_width(s_head_sub, 460);
    lv_obj_set_style_text_align(s_head_sub, LV_TEXT_ALIGN_CENTER, 0);

    s_btn_all = ui_util_button(s_list, "▶  播放全部", 220, 48, play_all_clicked, NULL);
    lv_obj_set_pos(s_btn_all, 120, 64);

    /* 骨架屏 */
    static const int skel_w[3] = { 210, 150, 180 };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_obj_create(s_list);
        ui_util_set_inert(b);
        lv_obj_set_size(b, skel_w[i], 18);
        lv_obj_set_pos(b, (460 - skel_w[i]) / 2, ROWS_Y + 22 + i * ROW_H);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_C_CARD), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 9, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_hidden(b, true);
        s_skel[i] = b;
    }

    for (int i = 0; i < ROWS; i++) make_row(i);

    /* ---- 顶上的标题(后建, 盖在列表上: 行从它底下滚过去) ---- */
    lv_obj_t *patch = lv_obj_create(root);
    ui_util_set_inert(patch);
    lv_obj_set_pos(patch, 0, 0);
    lv_obj_set_size(patch, 460, LIST_Y);
    lv_obj_set_style_bg_color(patch, lv_color_hex(UI_C_BG), 0);
    lv_obj_set_style_bg_opa(patch, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(patch, 0, 0);
    lv_obj_set_style_pad_all(patch, 0, 0);
    lv_obj_t *title = ui_util_label(root, UI_C_TEXT, "网易云音乐");
    lv_obj_set_pos(title, 0, 22);
    lv_obj_set_width(title, 460);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    /* ---- 状态文字(载入失败 / 空歌单): 列表中间 ---- */
    s_msg = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_set_pos(s_msg, 80, 200);
    lv_obj_set_width(s_msg, 300);
    lv_label_set_long_mode(s_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);

    /* ---- 迷你播放条 ---- */
    s_bar = lv_obj_create(root);
    lv_obj_set_pos(s_bar, BAR_X, BAR_Y);
    lv_obj_set_size(s_bar, BAR_W, BAR_H);
    lv_obj_set_style_radius(s_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_C_CARD), 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_bar, 1, 0);
    lv_obj_set_style_border_color(s_bar, lv_color_hex(UI_C_LINE), 0);
    lv_obj_set_style_pad_all(s_bar, 0, 0);
    lv_obj_add_event_cb(s_bar, bar_toggle_clicked, LV_EVENT_CLICKED, NULL);   /* 点条上的空白处 = 暂停 / 续播 */

    lv_obj_t *cover = lv_obj_create(s_bar);
    ui_util_set_inert(cover);
    lv_obj_set_pos(cover, 6, 6);
    lv_obj_set_size(cover, 40, 40);
    lv_obj_set_style_radius(cover, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cover, lv_color_hex(UI_C_LINE), 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cover, 0, 0);
    lv_obj_set_style_pad_all(cover, 0, 0);
    s_bar_icon = make_icon(s_bar, ICON_PX, 16, 16, UI_ICON_BARS, UI_C_PRIMARY, UI_C_LINE);

    s_bar_title = line_label(s_bar, UI_C_TEXT, 52, 13, 108);
    s_bar_next = make_icon(s_bar, BIGICON_PX, 170, 14, UI_ICON_NEXT, UI_C_TEXT, UI_C_CARD);
    lv_obj_t *btn_next = lv_button_create(s_bar);
    lv_obj_set_pos(btn_next, 160, 4);
    lv_obj_set_size(btn_next, BTN_PX, BTN_PX);
    lv_obj_set_style_radius(btn_next, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn_next, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_next, 0, 0);
    lv_obj_set_style_shadow_width(btn_next, 0, 0);
    lv_obj_set_style_pad_all(btn_next, 0, 0);
    lv_obj_add_event_cb(btn_next, bar_next_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_toggle = lv_button_create(s_bar);
    lv_obj_set_pos(btn_toggle, 210, 4);
    lv_obj_set_size(btn_toggle, BTN_PX, BTN_PX);
    lv_obj_set_style_radius(btn_toggle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn_toggle, lv_color_hex(UI_C_PRIMARY), 0);
    lv_obj_set_style_border_width(btn_toggle, 0, 0);
    lv_obj_set_style_shadow_width(btn_toggle, 0, 0);
    lv_obj_set_style_pad_all(btn_toggle, 0, 0);
    lv_obj_add_event_cb(btn_toggle, bar_toggle_clicked, LV_EVENT_CLICKED, NULL);
    s_bar_toggle = make_icon(btn_toggle, BIGICON_PX, 10, 10, UI_ICON_PLAY, UI_C_TEXT, UI_C_PRIMARY);
    lv_obj_set_hidden(s_bar, true);

    /* ---- 提示 ---- */
    s_toast = lv_obj_create(root);
    lv_obj_set_pos(s_toast, TOAST_X, TOAST_Y);
    lv_obj_set_size(s_toast, TOAST_W, TOAST_H);
    lv_obj_set_style_radius(s_toast, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x333333), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_toast, 0, 0);
    lv_obj_set_style_pad_all(s_toast, 0, 0);
    s_toast_label = ui_util_label(s_toast, UI_C_TEXT, "");
    lv_obj_center(s_toast_label);
    lv_obj_set_width(s_toast_label, TOAST_W - 24);
    lv_label_set_long_mode(s_toast_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_hidden(s_toast, true);
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();

    /* ---- 歌单头 ---- */
    char sub[96];
    if (m->lib_state == UI_LIB_LOADING && m->lib_count < m->lib_total && m->lib_total > 0) {
        snprintf(sub, sizeof(sub), "载入中 %" PRIu32 " / %" PRIu32 " 首", m->lib_count, m->lib_total);
    } else if (m->lib_state == UI_LIB_LOADING) {
        snprintf(sub, sizeof(sub), "载入中…");
    } else if (m->lib_count > 0) {
        char nick[40];
        nick_line(nick, sizeof(nick), m->login_nick);
        snprintf(sub, sizeof(sub), "%" PRIu32 " 首 · %s", m->lib_state == UI_LIB_READY ? m->lib_total : m->lib_count,
                 nick);
    } else {
        sub[0] = 0;
    }
    ui_util_set_text_if_changed(s_head_sub, c_head_sub, sizeof(c_head_sub), sub);
    ui_util_set_text_if_changed(s_head_name, c_head_name, sizeof(c_head_name),
                                m->lib_name[0] ? m->lib_name : "我喜欢的音乐");
    ui_util_set_hidden_if_changed(s_btn_all, &c_btn_all_on, !(m->lib_count > 0));

    /* ---- 状态覆盖层 ---- */
    bool skel = (m->lib_state == UI_LIB_LOADING && m->lib_count == 0);
    if (skel != c_skel_on) {
        c_skel_on = skel;
        for (int i = 0; i < 3; i++) lv_obj_set_hidden(s_skel[i], !skel);
    }
    const char *msg = "";
    if (m->lib_state == UI_LIB_ERROR) msg = "载入失败，稍后自动重试";
    else if (m->lib_state == UI_LIB_EMPTY) msg = "还没有喜欢的歌曲\n去网易云音乐 App 里点亮红心吧";
    else if (m->lib_state == UI_LIB_NONE) msg = "请先登录网易云音乐";
    ui_util_set_text_if_changed(s_msg, c_msg, sizeof(c_msg), msg);
    ui_util_set_hidden_if_changed(s_msg, &c_msg_on, (msg[0] == 0));

    /* ---- 行 ---- */
    if (m->lib_count != c_count) {
        if (m->lib_count < c_count) {
            /* 新的一份开始了(首数从多变少): 每一行都重新取数据, 不留着上一份的歌名 */
            for (int i = 0; i < ROWS; i++) s_rows[i].idx = -1;
        }
        c_count = m->lib_count;
        lv_obj_set_height(s_spacer, ROWS_Y + (int32_t)m->lib_count * ROW_H + 30);
    }
    bool refetch = (lv_tick_elaps(c_row_tick) > 1000);     /* 可播性可能变了(播放器试过之后置灰) */
    if (refetch) c_row_tick = lv_tick_get();
    rebind(refetch);

    /* ---- 迷你播放条 ---- */
    bool bar = (m->player_state != UI_PLAYER_IDLE);
    if (bar != c_bar_on) {
        c_bar_on = bar;
        lv_obj_set_hidden(s_bar, !bar);
        lv_obj_set_height(s_list, bar ? LIST_H_BAR : LIST_H_FULL);
    }
    if (bar) {
        const char *title = "";
        if (m->player_index >= 0 && (uint32_t)m->player_index < m->lib_count) {
            ui_lib_row_t d;
            if (ui_ctl_lib_row(m->player_index, &d) && d.valid) title = d.name;
        }
        ui_util_set_text_if_changed(s_bar_title, c_bar_title, sizeof(c_bar_title), title);
        bool paused = (m->player_state == UI_PLAYER_PAUSED);
        if (paused != c_bar_paused) {
            c_bar_paused = paused;
            redraw_icon(s_bar_toggle, BIGICON_PX, paused ? UI_ICON_PLAY : UI_ICON_PAUSE, UI_C_TEXT, UI_C_PRIMARY);
            redraw_icon(s_bar_icon, ICON_PX, UI_ICON_BARS, paused ? UI_C_TEXT2 : UI_C_PRIMARY, UI_C_LINE);
        }
    }

    /* ---- 提示: 来一条显示 2 秒 ---- */
    if (m->toast_seq != c_toast_seq) {
        c_toast_seq = m->toast_seq;
        ui_util_set_text_if_changed(s_toast_label, c_toast, sizeof(c_toast), toast_text(m->toast));
        c_toast_on = (m->toast != UI_TOAST_NONE);
        c_toast_at = lv_tick_get();
        lv_obj_set_hidden(s_toast, !c_toast_on);
    }
    if (c_toast_on && lv_tick_elaps(c_toast_at) > TOAST_MS) {
        c_toast_on = false;
        lv_obj_set_hidden(s_toast, true);
    }
}

const ui_page_ops_t ui_page_home = {
    .create = create,
    .refresh = refresh,
    .touch = NULL,
};
