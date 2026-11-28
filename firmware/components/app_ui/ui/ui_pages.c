/*
 * ui_pages.c —— 页面管理器 + 各页共用的小工具(接口见 ui_pages_internal.h)
 *
 * M0 时这里直接画触摸测试页; M1 起有多个页面(DESIGN.md §2: 配网页 → 登录页 → 主页),
 * 改成管理器: 开机把所有页面都建好, 在 LVGL 定时器里轮询 ui_model().page 决定显示哪个。
 * M2 加入登录页, 以及两个页面都要用的胶囊按钮; 画二维码挪到 ui_qr_draw.c(便于宿主测试)。
 * M3 加入主页(歌单列表 + 迷你播放条, ui_page_home.c)。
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
    ui_page_t want = ui_model()->page;
    if (want != s_shown) show(want);
    if ((unsigned)s_shown < UI_PAGE_COUNT) PAGES[s_shown]->refresh();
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
    poll_cb(NULL);
    lv_timer_create(poll_cb, UI_POLL_MS, NULL);
}

void ui_pages_touch(bool pressed, int x, int y)
{
    /* 只喂前台的页面(否则后台的触摸测试页会自己画红点) */
    if (s_shown == UI_PAGE_TOUCH_TEST && PAGES[UI_PAGE_TOUCH_TEST]->touch != NULL) {
        PAGES[UI_PAGE_TOUCH_TEST]->touch(pressed, x, y);
    }
}

void ui_pages_refresh(void)
{
    poll_cb(NULL);
}
