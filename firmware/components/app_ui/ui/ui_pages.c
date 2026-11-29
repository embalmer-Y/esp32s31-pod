/*
 * ui_pages.c —— 页面管理器 + 各页共用的小工具(接口见 ui_pages_internal.h)
 *
 * M0 时这里直接画触摸测试页; M1 起有多个页面(DESIGN.md §2: 配网页 → 登录页 → 主页),
 * 改成管理器: 开机把所有页面都建好, 在 LVGL 定时器里轮询 ui_model().page 决定显示哪个。
 * M2 加入登录页, 以及两个页面都要用的胶囊按钮; 画二维码挪到 ui_qr_draw.c(便于宿主测试)。
 * M3 加入主页(歌单列表 + 迷你播放条, ui_page_home.c)。
 * 2026-11-29 加入限时提示(文字 / 音量共用一个胶囊, 不属于任何页面): 原来提示条是主页自己的控件,
 * 按键调音量要弹音量提示, 两种提示是同一类事(显示 2 秒后消失), 合成一套。
 */
#include "ui_pages.h"

#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "ui_font_cjk.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define UI_POLL_MS 200            /* 轮询数据模型的周期 */

enum { UI_PAGE_COUNT = 5 };
static const ui_page_ops_t *const PAGES[UI_PAGE_COUNT] = {
    &ui_page_touch_test, &ui_page_prov, &ui_page_net, &ui_page_login, &ui_page_home,
};
static lv_obj_t *s_root[UI_PAGE_COUNT];
static ui_page_t s_shown;
static uint32_t c_vol_seq;       /* 上次看到的 volume_seq(音量提示) */

/* ==================== 共用工具 ==================== */
void ui_util_set_inert(lv_obj_t *o)
{
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
}

lv_obj_t *ui_util_label(lv_obj_t *parent, uint32_t color, const char *text)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_obj_set_style_text_color(lb, lv_color_hex(color), 0);
    ui_util_set_inert(lb);
    lv_label_set_text(lb, text != NULL ? text : "");
    return lb;
}

bool ui_util_set_text_if_changed(lv_obj_t *label, char *cache, size_t cap, const char *text)
{
    char tmp[144];
    if (cap > sizeof(tmp)) return false;              /* 调用方的缓存别超过这个尺寸 */
    if (text == NULL) text = "";
    snprintf(tmp, cap, "%s", text);                   /* 先截断到缓存容量, 再比较 */
    if (strcmp(cache, tmp) == 0) return false;
    memcpy(cache, tmp, cap);
    lv_label_set_text(label, cache);
    return true;
}

void ui_util_set_text_color_if_changed(lv_obj_t *label, uint32_t *cache, uint32_t color)
{
    if (*cache == color) return;
    *cache = color;
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
}

void ui_util_set_hidden_if_changed(lv_obj_t *o, bool *cache, bool hidden)
{
    if (*cache == hidden) return;
    *cache = hidden;
    lv_obj_set_hidden(o, hidden);
}

lv_obj_t *ui_util_button(lv_obj_t *parent, const char *text, int32_t w, int32_t h,
                         lv_event_cb_t clicked, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_C_PRIMARY), 0);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_t *lb = ui_util_label(btn, UI_C_TEXT, text);
    lv_obj_center(lb);
    lv_obj_add_event_cb(btn, clicked, LV_EVENT_CLICKED, user_data);
    return btn;
}

/* ==================== 限时提示(接口说明见 ui_pages_internal.h) ==================== */
#define HINT_W      320
#define HINT_H      44
#define HINT_X      70
#define HINT_Y      314             /* 迷你播放条上方(圆屏顶部的尖角放不下这么宽的条) */
#define HINT_MS     2000
#define HINT_PAD    18              /* 胶囊内左右留白 */
#define HINT_BAR_X  80              /* 音量条: "音量"两个字之后 */
#define HINT_BAR_W  140
#define HINT_BAR_H  8
#define HINT_PCT_W  72              /* 百分比那一栏的宽度(靠右对齐) */

static lv_obj_t *s_hint;
static lv_obj_t *s_hint_label;      /* 文字提示的正文 / 音量提示的百分比 */
static lv_obj_t *s_hint_title;      /* "音量" */
static lv_obj_t *s_hint_track;      /* 音量条的底 */
static lv_obj_t *s_hint_fill;       /* 音量条的填充(宽度 = 百分比) */
static bool      s_hint_on;
static bool      s_hint_vol;        /* 现在显示的是不是音量提示 */
static int32_t   s_hint_at;         /* 开始显示的时刻(lv_tick) */
static int       c_hint_pct = -1;
static char      c_hint_text[64];

/* 一个没边框、没内边距、不参与点击的纯色块 */
static lv_obj_t *hint_box(lv_obj_t *parent, int w, int h, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
    ui_util_set_inert(o);
    return o;
}

/* 挂在屏幕对象下、建在所有页面之后: 不属于任何页面(切页带不走), 排在最上层, 又能继承屏幕上的中文字体。
 * (2026-11-29 板上抓到: 第一版挂在 lv_layer_top 上 —— 那不是屏幕对象的子树, 标签继承不到中文字体,
 * 截屏命令也截不到它) */
static void hint_create(lv_obj_t *parent)
{
    s_hint = hint_box(parent, HINT_W, HINT_H, 0x333333);
    lv_obj_set_pos(s_hint, HINT_X, HINT_Y);

    /* 音量提示的三样: 标题、条、填充 */
    s_hint_title = ui_util_label(s_hint, UI_C_TEXT, "音量");
    lv_obj_align(s_hint_title, LV_ALIGN_LEFT_MID, HINT_PAD, 0);
    s_hint_track = hint_box(s_hint, HINT_BAR_W, HINT_BAR_H, UI_C_TEXT3);
    lv_obj_align(s_hint_track, LV_ALIGN_LEFT_MID, HINT_BAR_X, 0);
    s_hint_fill = hint_box(s_hint_track, HINT_BAR_W, HINT_BAR_H, UI_C_PRIMARY);
    lv_obj_align(s_hint_fill, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_hidden(s_hint_track, true);

    /* 正文: 先按文字提示摆(居中占满); 显示音量时改成靠右只放百分比 */
    s_hint_label = ui_util_label(s_hint, UI_C_TEXT, "");
    lv_obj_center(s_hint_label);
    lv_obj_set_width(s_hint_label, HINT_W - 2 * HINT_PAD);
    lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_hidden(s_hint, true);
}

/* 显示并开始计时。vol = 这是一条音量提示。同一种提示已经在显示: 只重新计时 */
static void hint_show(bool vol)
{
    s_hint_at = lv_tick_get();
    if (s_hint_on && s_hint_vol == vol) return;
    s_hint_on = true;
    s_hint_vol = vol;
    lv_obj_set_hidden(s_hint_title, !vol);
    lv_obj_set_hidden(s_hint_track, !vol);
    if (vol) {
        lv_obj_set_width(s_hint_label, HINT_PCT_W);
        lv_obj_align(s_hint_label, LV_ALIGN_RIGHT_MID, -HINT_PAD, 0);
        lv_obj_set_style_text_align(s_hint_label, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_MODE_CLIP);
    } else {
        lv_obj_set_width(s_hint_label, HINT_W - 2 * HINT_PAD);
        lv_obj_center(s_hint_label);
        lv_obj_set_style_text_align(s_hint_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_MODE_DOTS);
    }
    lv_obj_set_hidden(s_hint, false);
}

void ui_hint_text(const char *text)
{
    if (text == NULL) text = "";
    if (text[0] == 0) {                         /* 收起 */
        s_hint_on = false;
        lv_obj_set_hidden(s_hint, true);
        return;
    }
    (void)ui_util_set_text_if_changed(s_hint_label, c_hint_text, sizeof(c_hint_text), text);
    hint_show(false);
}

void ui_hint_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (!s_hint_on || !s_hint_vol || percent != c_hint_pct) {
        c_hint_pct = percent;
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", percent);
        lv_label_set_text(s_hint_label, buf);
        lv_obj_set_width(s_hint_fill, (int32_t)HINT_BAR_W * percent / 100);
        lv_obj_set_hidden(s_hint_fill, percent <= 0);
    }
    hint_show(true);
}

void ui_hint_poll(void)
{
    if (s_hint_on && lv_tick_elaps(s_hint_at) > HINT_MS) {
        s_hint_on = false;
        lv_obj_set_hidden(s_hint, true);
    }
}

/* ==================== 管理器 ==================== */
static void show(ui_page_t page)
{
    if ((unsigned)page >= UI_PAGE_COUNT) return;
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_hidden(s_root[i], i != (int)page);
    }
    s_shown = page;
}

static void poll_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    const ui_model_t *m = ui_model();
    ui_page_t want = m->page;
    if (want != s_shown) show(want);
    if ((unsigned)s_shown < UI_PAGE_COUNT) PAGES[s_shown]->refresh();
    /* 音量提示与页面无关(哪个页面在前台都可能按音量键), 所以在管理器里看 */
    if (m->hint.volume_seq != c_vol_seq) {
        c_vol_seq = m->hint.volume_seq;
        ui_hint_volume(m->sys.volume);
    }
    ui_hint_poll();
}

void ui_pages_create(int h_res, int v_res)
{
    (void)h_res; (void)v_res;     /* 页面按 460×460 固定布局(本产品只有这一块屏) */
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(UI_C_BG), 0);
    lv_obj_set_style_text_font(scr, &ui_font_cjk18, 0);
    lv_obj_set_scrollable(scr, false);

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_t *root = lv_obj_create(scr);
        ui_util_set_inert(root);
        lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
        lv_obj_set_pos(root, 0, 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(root, 0, 0);
        lv_obj_set_style_pad_all(root, 0, 0);
        lv_obj_set_scrollbar_mode(root, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_hidden(root, true);
        s_root[i] = root;
        PAGES[i]->create(root, 460, 460);
    }
    s_shown = (ui_page_t)-1;
    hint_create(scr);
    poll_cb(NULL);
    lv_timer_create(poll_cb, UI_POLL_MS, NULL);
}

void ui_pages_touch(bool pressed, int x, int y)
{
    /* 转给前台的页面(否则后台的触摸测试页会自己画红点); 哪个页面关心触摸由它自己的 touch 决定 ——
     * 现在只有触摸测试页实现了 touch, 别的页面跟着 LVGL 的输入设备走, 不需要这一份 */
    if ((unsigned)s_shown < UI_PAGE_COUNT && PAGES[s_shown]->touch != NULL) {
        PAGES[s_shown]->touch(pressed, x, y);
    }
}

void ui_pages_refresh(void)
{
    poll_cb(NULL);
}
