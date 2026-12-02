/*
 * ui_pages.c —— 页面管理器 + 三级业务导航栈 + 左滑返回手势 + 共用小工具
 *
 * 系统级流程由设备后端(ui_model()->page)决定:
 *   配网页 / 联网状态页 / 登录页 / 触摸测试页(保持原有深色风格不改) / 主页(UI_PAGE_HOME)。
 * 登录后进入 UI_PAGE_HOME 时, 本文件在内部维护三级业务导航栈(设计稿 §1):
 *   UI_SUB_HOME(推荐页) → UI_SUB_LIST(播放列表页, 三源共用模板) → UI_SUB_PLAYER(单曲播放页)。
 *
 * 手势接入: 每一拍的触摸经 ui_pages_touch() 喂给手势判定(真实手指和控制台 tap/drag 注入走的是同一个入口 ——
 * 注入在 main/ui_port_touch.c 里也调 app_ui_touch)。没有挂 LVGL 输入设备的事件: 2026-11-30 上板验出, LVGL 9.6 给
 * 输入设备自己只发 按下 / 松开 / 点击, **不发"按住移动"**(lv_indev.c 的 send_event), 手势拿不到中间点、永远锁不了方向。
 *
 * 限时提示(ui_hint): 全机共用、同一时刻只有一条, 统一在本管理器里轮询 volume_seq 与 toast_seq。
 *   - 文字提示(播放器的"已跳过"等): 横向胶囊 (80, 264, 300×44), 在列表底栏上方;
 *   - 音量提示(用户 2026-11-30 定"换到右侧", 之后按真机观感改了两次): 右上角的横向小条 (308, 14, 140×36), 右边与卡片对齐 ——
 *     左边百分比(没有"音量"两个字), 右边 10px 粗、从左往右充的横向轨道。标题那一行的右端在各页都是空的, 不压任何东西。
 */
#include "ui_pages.h"

#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "ui_font_cjk.h"
#include "ui_gesture.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define UI_POLL_MS 200            /* 轮询数据模型的周期 */

static const ui_sub_ops_t *const SUB_PAGES[UI_SUB_COUNT] = {
    &ui_sub_home,
    &ui_sub_list,
    &ui_sub_player,
};

static lv_obj_t     *s_sub_root[UI_SUB_COUNT];
static ui_sub_page_t s_sub = UI_SUB_HOME;
static ui_source_t   s_viewed_src = UI_SRC_LIKED;
static ui_gesture_t  s_gest;

static void home_create(lv_obj_t *root, int w, int h);
static void home_refresh(void);

static const ui_page_ops_t s_home_container = {
    .create = home_create,
    .refresh = home_refresh,
    .touch = NULL,
};

enum { UI_PAGE_COUNT = 5 };
static const ui_page_ops_t *const PAGES[UI_PAGE_COUNT] = {
    &ui_page_touch_test, &ui_page_prov, &ui_page_net, &ui_page_login, &s_home_container,
};
static lv_obj_t *s_root[UI_PAGE_COUNT];
static ui_page_t s_shown;
static uint32_t  c_vol_seq;       /* 上次看到的 volume_seq(音量提示) */
static uint32_t  c_toast_seq;     /* 上次看到的 toast_seq(播放器提示) */

/* ==================== 共用工具 ==================== */

void ui_util_set_inert(lv_obj_t *o)
{
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
}

void ui_util_plain_obj(lv_obj_t *o)
{
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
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

uint16_t ui_util_rgb565(uint32_t hex)
{
    return lv_color_to_u16(lv_color_hex(hex));
}

void ui_util_icon_redraw(lv_obj_t *canvas, int px, ui_icon_t icon, uint32_t fg, uint32_t bg)
{
    if (canvas == NULL) return;
    void *buf = lv_obj_get_user_data(canvas);
    if (buf == NULL) return;
    ui_icon_draw((uint16_t *)buf, px, icon, ui_util_rgb565(fg), ui_util_rgb565(bg));
    lv_obj_invalidate(canvas);
}

/* ---- 现成图标(ui_img_icons.h) ----
 * 位图是 A8(只有透明度)。LVGL 画 A8 图像时把透明度当蒙版、颜色取 draw_dsc 的 recolor, 所以颜色随时可换、
 * 同一个位图能用在不同底色上(渐变卡片、红圆里、徽章里), 边缘按透明度与底色混合。
 * image_recolor_opa 必须设成不透明(255), 不能留默认的 0: 默认主题给"按下态"的按钮挂了一条 recolor(35% 黑), 子对象的
 * 图像会递归继承它; LVGL 合成两者时(9.6 的 image_apply_layer_recolor), 图像自己的 recolor_opa 为 0 就直接用主题那条
 * —— A8 图像于是整个画成黑色(2026-12-01 上板按住底栏键时看到图标变黑)。设成 255 后两者按"按下变淡 35%"正常叠加 */
#define UI_IMG_OPA LV_OPA_COVER

void ui_util_img_set_color(lv_obj_t *img, uint32_t color)
{
    if (img == NULL) return;
    lv_obj_set_style_image_recolor(img, lv_color_hex(color), 0);
    lv_obj_set_style_image_recolor_opa(img, UI_IMG_OPA, 0);
}

void ui_util_img_set_src(lv_obj_t *img, const lv_image_dsc_t *src)
{
    if (img == NULL || src == NULL) return;
    lv_image_set_src(img, src);
}

lv_obj_t *ui_util_img_create(lv_obj_t *parent, const lv_image_dsc_t *src, uint32_t color, int x, int y)
{
    lv_obj_t *img = lv_image_create(parent);
    ui_util_set_inert(img);
    lv_image_set_src(img, src);             /* 尺寸自动等于位图(em 框) */
    ui_util_img_set_color(img, color);
    lv_obj_set_pos(img, x, y);
    return img;
}

lv_obj_t *ui_util_icon_create(lv_obj_t *parent, int px, int x, int y,
                              ui_icon_t icon, uint32_t fg, uint32_t bg)
{
    lv_obj_t *c = lv_canvas_create(parent);
    ui_util_set_inert(c);
    lv_obj_set_size(c, px, px);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_radius(c, 0, 0);
    void *buf = lv_malloc((size_t)px * (size_t)px * sizeof(uint16_t));
    if (buf != NULL) {
        lv_canvas_set_buffer(c, buf, px, px, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_user_data(c, buf);
        ui_util_icon_redraw(c, px, icon, fg, bg);
    }
    return c;
}

void ui_util_digits_redraw(lv_obj_t *canvas, int w, int h,
                           int value, uint32_t fg, uint32_t bg_top, uint32_t bg_bot)
{
    if (canvas == NULL) return;
    void *buf = lv_obj_get_user_data(canvas);
    if (buf == NULL) return;
    ui_digits_draw_grad((uint16_t *)buf, w, h, value,
                        ui_util_rgb565(fg), ui_util_rgb565(bg_top), ui_util_rgb565(bg_bot));
    lv_obj_invalidate(canvas);
}

lv_obj_t *ui_util_digits_create(lv_obj_t *parent, int w, int h, int x, int y,
                                int value, uint32_t fg, uint32_t bg_top, uint32_t bg_bot)
{
    lv_obj_t *c = lv_canvas_create(parent);
    ui_util_set_inert(c);
    lv_obj_set_size(c, w, h);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_radius(c, 0, 0);
    void *buf = lv_malloc((size_t)w * (size_t)h * sizeof(uint16_t));
    if (buf != NULL) {
        lv_canvas_set_buffer(c, buf, w, h, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_user_data(c, buf);
        ui_util_digits_redraw(c, w, h, value, fg, bg_top, bg_bot);
    }
    return c;
}

const char *ui_source_title(ui_source_t src)
{
    switch (src) {
    case UI_SRC_DAILY: return "每日推荐";
    case UI_SRC_HOT:   return UI_CFG_HOT_TITLE;
    case UI_SRC_LIKED: return "我喜欢的音乐";
    default:           return "播放列表";
    }
}

/* ==================== 限时提示(位置调至 y=276, 避免遮挡底栏) ==================== */
#define HINT_W      300
#define HINT_H      44
#define HINT_X      80
#define HINT_Y      264             /* 文字提示: 底栏分隔线在列表页是 y=314(第三轮改版), 提示条底边 308 留 6px; 角点距圆心 169 <= 218(主开发 Agent 2026-11-30 按界面 Agent 的建议上移) */
#define HINT_MS     2000
#define HINT_PAD    18              /* 胶囊内左右留白 */

/* 音量提示。沿革: 2026-11-30 第二轮按用户"换到右侧"做成贴右缘的竖条(当时屏幕被当成圆的, 位置按安全圆定);
 * 深夜用户嫌"太拥挤", 去掉"音量"两个字; 之后用户看真机照片说"内部的音量条太细了, 位置上也感觉有些突兀" ——
 * 竖条骑在主页上下两张卡的交界处。现在改成右上角的横向小条: 右边与卡片的右边对齐(离屏幕边 12px), 在标题那一行的右端
 * (主页 / 列表 / 单曲页的标题都是居中的, 那里是空的), 不会骑在任何交界上。左边百分比, 右边 10px 粗的横向轨道。 */
#define VOL_X       308             /* 右边 448 = 卡片的右边缘 */
#define VOL_Y       14
#define VOL_W       140
#define VOL_H       36
#define VOL_BAR_W   66
#define VOL_BAR_H   10
#define VOL_BAR_X   66
#define VOL_BAR_Y   ((VOL_H - VOL_BAR_H) / 2)
#define VOL_TEXT_X  12
#define VOL_TEXT_W  48
#define VOL_TEXT_H  27              /* 百分比一行(18px 字库的行高) */
/* 文字框(27px 行高)本身居中的话数字会偏上: 行框里字形的上方留白比下方少。按板上截屏量的: 那样数字占 y=18..31、中心比胶囊中心高 7px
 * (用户 2026-11-30: "音量百分比比较偏上"), 所以往下挪 7px(数字占 y=25..38, 中心 31.5 = 胶囊中心) */
#define VOL_TEXT_Y  (((VOL_H - VOL_TEXT_H) / 2) + 7)

static lv_obj_t *s_hint;            /* 文字提示的横向胶囊 */
static lv_obj_t *s_hint_label;      /* 文字提示的正文 */
static bool      s_hint_on;
static uint32_t  s_hint_at;         /* 开始显示的时刻(lv_tick) */
static char      c_hint_text[64];

static lv_obj_t *s_vol;             /* 音量提示: 右上角的横向小条 */
static lv_obj_t *s_vol_pct;         /* 百分比 */
static lv_obj_t *s_vol_track;       /* 横向轨道的底 */
static lv_obj_t *s_vol_fill;        /* 轨道的填充(宽度 = 百分比) */
static int       c_vol_pct = -1;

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

static void hint_create(lv_obj_t *parent)
{
    s_hint = hint_box(parent, HINT_W, HINT_H, 0x333333);
    lv_obj_set_pos(s_hint, HINT_X, HINT_Y);
    s_hint_label = ui_util_label(s_hint, UI_C_TEXT, "");
    lv_obj_center(s_hint_label);
    lv_obj_set_width(s_hint_label, HINT_W - 2 * HINT_PAD);
    lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_hidden(s_hint, true);

    /* 音量提示: 右上角的横向小条(挂在同一个屏幕对象下, 哪个页面在前台都看得到) */
    s_vol = hint_box(parent, VOL_W, VOL_H, 0x333333);
    lv_obj_set_pos(s_vol, VOL_X, VOL_Y);
    s_vol_pct = ui_util_label(s_vol, UI_C_TEXT, "");
    lv_obj_set_pos(s_vol_pct, VOL_TEXT_X, VOL_TEXT_Y);
    lv_obj_set_size(s_vol_pct, VOL_TEXT_W, VOL_TEXT_H);
    lv_obj_set_style_text_align(s_vol_pct, LV_TEXT_ALIGN_CENTER, 0);
    s_vol_track = hint_box(s_vol, VOL_BAR_W, VOL_BAR_H, UI_C_TEXT3);
    lv_obj_set_pos(s_vol_track, VOL_BAR_X, VOL_BAR_Y);
    s_vol_fill = hint_box(s_vol_track, VOL_BAR_W, VOL_BAR_H, UI_C_PRIMARY);
    lv_obj_align(s_vol_fill, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_hidden(s_vol, true);
}

/* 同一时刻只显示一条: 来了文字提示就收起音量条, 来了音量提示就收起文字条。后到的顶掉先到的、重新计时 */
static void hint_hide_all(void)
{
    s_hint_on = false;
    lv_obj_set_hidden(s_hint, true);
    lv_obj_set_hidden(s_vol, true);
}

void ui_hint_text(const char *text)
{
    if (text == NULL) text = "";
    if (text[0] == 0) {
        hint_hide_all();
        return;
    }
    (void)ui_util_set_text_if_changed(s_hint_label, c_hint_text, sizeof(c_hint_text), text);
    lv_obj_set_hidden(s_vol, true);
    s_hint_on = true;
    s_hint_at = lv_tick_get();
    lv_obj_set_hidden(s_hint, false);
}

void ui_hint_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent != c_vol_pct) {
        c_vol_pct = percent;
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", percent);
        lv_label_set_text(s_vol_pct, buf);
        lv_obj_set_width(s_vol_fill, (int32_t)VOL_BAR_W * percent / 100);
        lv_obj_set_hidden(s_vol_fill, percent <= 0);
    }
    lv_obj_set_hidden(s_hint, true);
    s_hint_on = true;
    s_hint_at = lv_tick_get();
    lv_obj_set_hidden(s_vol, false);
}

void ui_hint_poll(void)
{
    if (s_hint_on && lv_tick_elaps(s_hint_at) > HINT_MS) hint_hide_all();
}

static const char *toast_text(ui_toast_t t)
{
    switch (t) {
    /* 中文句子用全角标点: 这个字库里半角逗号渲染偏小 */
    case UI_TOAST_SKIP:     return "该歌曲暂时无法播放，已跳过";
    case UI_TOAST_NET:      return "网络出错，播放已停止";
    case UI_TOAST_ALL_SKIP: return "连着太多首都无法播放，已停止";
    case UI_TOAST_TRIAL:    return "这首歌只能试听片段";
    default:                return "";
    }
}

/* ==================== 登录后三级业务导航栈 ==================== */

static void switch_sub(ui_sub_page_t next)
{
    if ((unsigned)next >= UI_SUB_COUNT) return;
    if (next != s_sub) {
        if ((unsigned)s_sub < UI_SUB_COUNT && SUB_PAGES[s_sub]->on_leave != NULL) {
            SUB_PAGES[s_sub]->on_leave();
        }
        for (int i = 0; i < UI_SUB_COUNT; i++) {
            lv_obj_set_hidden(s_sub_root[i], i != (int)next);
        }
        s_sub = next;
        if (SUB_PAGES[s_sub]->on_enter != NULL) {
            SUB_PAGES[s_sub]->on_enter();
        }
    }
    if (s_shown == UI_PAGE_HOME && SUB_PAGES[s_sub]->refresh != NULL) {
        SUB_PAGES[s_sub]->refresh();
    }
}

void ui_nav_open_list(ui_source_t src)
{
    if ((unsigned)src >= UI_SRC_COUNT) return;
    bool src_changed = (s_viewed_src != src);
    s_viewed_src = src;
    ui_ctl_load_source(src);
    if (s_sub == UI_SUB_LIST && src_changed) {
        if (SUB_PAGES[UI_SUB_LIST]->on_leave != NULL) SUB_PAGES[UI_SUB_LIST]->on_leave();
        if (SUB_PAGES[UI_SUB_LIST]->on_enter != NULL) SUB_PAGES[UI_SUB_LIST]->on_enter();
        if (SUB_PAGES[UI_SUB_LIST]->refresh != NULL) SUB_PAGES[UI_SUB_LIST]->refresh();
        return;
    }
    switch_sub(UI_SUB_LIST);
}

void ui_nav_open_player(void)
{
    switch_sub(UI_SUB_PLAYER);
}

void ui_nav_back(void)
{
    if (s_sub == UI_SUB_PLAYER) {
        switch_sub(UI_SUB_LIST);
    } else if (s_sub == UI_SUB_LIST) {
        switch_sub(UI_SUB_HOME);
    }
}

ui_source_t ui_nav_source(void)
{
    return s_viewed_src;
}

ui_sub_page_t ui_nav_current(void)
{
    return s_sub;
}

bool ui_nav_suppress_click(void)
{
    return ui_gesture_should_suppress_click(&s_gest);
}

static void home_create(lv_obj_t *root, int w, int h)
{
    /* 业务页统一使用 AMOLED 近纯黑底, 不改动配网 / 联网 / 登录页的原有背景色 */
    lv_obj_set_style_bg_color(root, lv_color_hex(UI_MC_BG), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    for (int i = 0; i < UI_SUB_COUNT; i++) {
        lv_obj_t *sr = lv_obj_create(root);
        ui_util_set_inert(sr);
        ui_util_plain_obj(sr);
        lv_obj_set_size(sr, w, h);
        lv_obj_set_pos(sr, 0, 0);
        lv_obj_set_scrollbar_mode(sr, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_hidden(sr, i != (int)UI_SUB_HOME);
        s_sub_root[i] = sr;
        SUB_PAGES[i]->create(sr, w, h);
    }
    s_sub = UI_SUB_HOME;
}

static void home_refresh(void)
{
    if ((unsigned)s_sub < UI_SUB_COUNT && SUB_PAGES[s_sub]->refresh != NULL) {
        SUB_PAGES[s_sub]->refresh();
    }
}

/* ==================== 左滑返回手势接入 ==================== */

static void handle_gesture(bool pressed, int x, int y)
{
    bool can_back = (s_shown == UI_PAGE_HOME &&
                     (s_sub == UI_SUB_LIST || s_sub == UI_SUB_PLAYER));
    if (!can_back) {
        if (pressed && s_gest.suppress_click) {
            ui_gesture_reset(&s_gest);
        }
        return;
    }
    ui_gest_event_t ev = ui_gesture_feed(&s_gest, pressed, x, y, lv_tick_get());
    if (ev == UI_GEST_EVENT_BACK) {
        ui_nav_back();
    }
}

/* ==================== 系统级页面管理器 ==================== */

static void show(ui_page_t page)
{
    if ((unsigned)page >= UI_PAGE_COUNT) return;
    /* 切离 HOME 时通知当前子页离场(如停动画定时器)并复位手势 */
    if (s_shown == UI_PAGE_HOME && page != UI_PAGE_HOME) {
        if ((unsigned)s_sub < UI_SUB_COUNT && SUB_PAGES[s_sub]->on_leave != NULL) {
            SUB_PAGES[s_sub]->on_leave();
        }
        ui_gesture_reset(&s_gest);
    }
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_hidden(s_root[i], i != (int)page);
    }
    ui_page_t prev = s_shown;
    s_shown = page;
    /* 重新进入 HOME 时落回推荐页, 保证登录/切页回来状态可预期 */
    if (page == UI_PAGE_HOME && prev != UI_PAGE_HOME) {
        ui_gesture_reset(&s_gest);
        if (s_sub != UI_SUB_HOME) {
            for (int i = 0; i < UI_SUB_COUNT; i++) {
                lv_obj_set_hidden(s_sub_root[i], i != (int)UI_SUB_HOME);
            }
            s_sub = UI_SUB_HOME;
        }
        if (SUB_PAGES[UI_SUB_HOME]->on_enter != NULL) {
            SUB_PAGES[UI_SUB_HOME]->on_enter();
        }
    }
}

static void poll_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    const ui_model_t *m = ui_model();
    ui_page_t want = m->page;
    if (want != s_shown) show(want);
    if ((unsigned)s_shown < UI_PAGE_COUNT) PAGES[s_shown]->refresh();

    /* 音量提示与播放器 toast 均全机共用, 在管理器里统一看序号 */
    if (m->hint.volume_seq != c_vol_seq) {
        c_vol_seq = m->hint.volume_seq;
        ui_hint_volume(m->sys.volume);
    }
    if (m->hint.toast_seq != c_toast_seq) {
        c_toast_seq = m->hint.toast_seq;
        ui_hint_text(toast_text(m->hint.toast));
    }
    ui_hint_poll();
}

void ui_pages_create(int h_res, int v_res)
{
    (void)h_res; (void)v_res;     /* 页面按 460×460 固定布局 */
    ui_gesture_init(&s_gest, NULL);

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
    if ((unsigned)s_shown < UI_PAGE_COUNT && PAGES[s_shown]->touch != NULL) {
        PAGES[s_shown]->touch(pressed, x, y);
    }
    handle_gesture(pressed, x, y);       /* 先于 LVGL 处理这一拍: 锁定了横向就抑制随后的点击 */
}

void ui_pages_refresh(void)
{
    poll_cb(NULL);
}
