/*
 * ui_page_home.c —— 推荐主页(UI_SUB_HOME, 第五轮: 460×460 方屏 1+2 网格铺满布局)
 *
 * 屏幕为 2 寸方形 460×460 AMOLED(整块均可显示), 去掉顶部标题与一切圆屏几何。
 * 采用 12 / 214 / 8 / 214 / 12 纵横等距模数网格(外边距四边各 12px, 缝 8px, 无 clip_corner):
 *   - 顶部主卡(每日推荐):    (12,  12, 436×214), 品牌深红渐变 + 1px 描边(r=18)
 *       · 左侧深酒红日期块:            屏幕 (32, 38, 108×162), 月份 + 64px 大号数字(未同步时 48px 日历)
 *       · 主标题 "每日推荐 · N 首":    屏幕 (160, 54, 222×27) + 1px 发丝线 (y=94)
 *       · 今日推荐预告 2 首:           屏幕 (160, 112, 222×27) & (160, 150, 222×27)
 *       · 右上装饰箭头:                屏幕 (400, 54, 28×28)
 *   - 左下副卡(热门歌曲):    (12, 234, 214×214), 金属冷灰渐变 + 1px 描边(r=18)
 *       · 左上 60×60 圆形徽章(40×40 柱状图图标): 屏幕 (32, 258)
 *       · 右上 28×28 箭头:             屏幕 (178, 274)
 *       · 标题 "热门歌曲":             屏幕 (32, 356, 174×27)
 *       · 副文案 "N 首" / 状态:        屏幕 (32, 390, 174×27)
 *   - 右下副卡(我喜欢的音乐): (234, 234, 214×214), 暗红酒渐变 + 1px 描边(r=18)
 *       · 左上 60×60 圆形红心徽章(40×40 红心): 屏幕 (254, 258)
 *       · 右上 28×28 箭头:             屏幕 (400, 274)
 *       · 标题 "我喜欢的音乐":         屏幕 (254, 356, 174×27)
 *       · 副文案 "N 首" / 状态:        屏幕 (254, 390, 174×27)
 *   - 顶层三块透明点击热区:  (0,0,460×230) / (0,230,230×230) / (230,230,230×230),
 *                            覆盖整屏含外边距与缝, 互斥无死区, 按压态联动底层卡片高亮。
 *
 * 所有文字、图标、大号日期均距各自卡片边 >= 20px(距屏幕边 >= 32px >= 16px)。
 * 图标都是现成的位图(ui_img_icons.h), 不手画(用户 2026-12-01): 箭头是 Lucide 的线宽版, 红心 / 柱状图 / 日历是 Phosphor 的实心版。
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"
#include "ui_img_icons.h"
#include "ui_dither.h"

#define LINE_H          27

/* 12 / 214 / 8 / 214 / 12 纵横对称模数方格(可用 436×436) */
#define HOME_MARGIN     UI_PAGE_MARGIN                        /* 12 */
#define HOME_GAP        8                                     /* <= 8px */
#define HOME_RADIUS     18

#define HERO_X          HOME_MARGIN                           /* 12 */
#define HERO_Y          HOME_MARGIN                           /* 12 */
#define HERO_W          UI_CONTENT_W                          /* 436 */
#define HERO_H          214                                   /* y=12..226 */

#define SUB_Y           (HERO_Y + HERO_H + HOME_GAP)          /* 234 */
#define SUB_H           (UI_SCREEN_H - HOME_MARGIN - SUB_Y)   /* 214: y=234..448 */
#define SUB_W           ((UI_CONTENT_W - HOME_GAP) / 2)       /* 214 */
#define SUB_L_X         HOME_MARGIN                           /* 12..226 */
#define SUB_R_X         (SUB_L_X + SUB_W + HOME_GAP)          /* 234..448 */

/* 顶层透明点击热区(平分 8px 缝与 12px 外边距, 覆盖整屏 460×460, 无重叠无死区) */
#define HIT_SPLIT_Y     (HERO_Y + HERO_H + HOME_GAP / 2)      /* 230 */
#define HIT_SPLIT_X     (SUB_L_X + SUB_W + HOME_GAP / 2)      /* 230 */

/* 顶部主卡内部几何(卡片有 1px border, 子坐标原点 = 屏幕 (13, 13)) */
#define DATE_BOX_X      19                                    /* 屏幕 x=32..140 */
#define DATE_BOX_Y      25                                    /* 屏幕 y=38..200 */
#define DATE_BOX_W      108
#define DATE_BOX_H      162
#define DATE_DIG_W      88
#define DATE_DIG_H      64                                    /* 大号数字 64px */
#define HERO_TXT_X      147                                   /* 屏幕 x=160..382 (< 386 音量条) */
#define HERO_TXT_W      222
#define CHEV_PX         28                                    /* 箭头位图的 em 框 */
#define HERO_CHEV_X     387                                   /* 屏幕 x=400..428 */
#define HERO_CHEV_Y     41                                    /* 屏幕 y=54..82 */

/* 底部双副卡内部几何(卡片有 1px border, 子坐标原点 = (card_x + 1, 235)) */
#define SUB_BADGE_SZ    60
#define SUB_PAD_IN      19                                    /* 距卡片外边 20px (>= 16px) */
#define SUB_BADGE_Y     23                                    /* 屏幕 y=258..318 */
#define SUB_CHEV_X      (SUB_W - 2 - SUB_PAD_IN - CHEV_PX)    /* 169 -> 距卡右边 20px */
#define SUB_CHEV_Y      (SUB_BADGE_Y + (SUB_BADGE_SZ - CHEV_PX) / 2) /* 41 -> 屏幕 y=276 */
#define SUB_TXT_W       (SUB_W - 2 - 2 * SUB_PAD_IN)          /* 174 */
#define SUB_TITLE_Y     121                                   /* 屏幕 y=356..383 (> 325 音量/提示) */
#define SUB_SUB_Y       155                                   /* 屏幕 y=390..417 */

enum {
    CARD_IDX_DAILY = 0,
    CARD_IDX_HOT = 1,
    CARD_IDX_LIKED = 2,
    CARD_COUNT = 3,
};

/* 大号日期组件(带变更检测; month/day==0 时自动回退为日历图标, 绝不显示 0) */
typedef struct {
    lv_obj_t *month_lb;
    lv_obj_t *digits_cv;
    lv_obj_t *fallback_cv;
    int       dig_w;
    int       dig_h;
    uint32_t  fg;
    uint32_t  bg_top;
    uint32_t  bg_bot;
    int       c_month;
    int       c_day;
    char      c_month_txt[16];
} home_date_t;

/* 三张卡片的常态 / 按压态纵向渐变描述(LVGL 持有指针, 须 static 常驻) */
static uint8_t s_card_canvas_missing;     /* 有卡片的画布缓冲没申请到(内存不够): 这种情况下退回 LVGL 自己的渐变 */

static home_date_t   s_date;
static lv_obj_t     *s_hero_hdr;
static lv_obj_t     *s_hero_pre[2];
static lv_obj_t     *s_hot_sub;
static lv_obj_t     *s_liked_sub;

static char          c_hero_hdr[64];
static char          c_hero_pre[2][112];
static char          c_hot_sub[48];
static char          c_liked_sub[48];
static uint32_t      c_preview_tick;
static uint32_t      c_daily_count = 0xFFFFFFFFu;

/* ==================== 数据格式化与交互回调 ==================== */

static void card_clicked(lv_event_t *e)
{
    if (ui_nav_suppress_click()) return;
    ui_source_t src = (ui_source_t)(intptr_t)lv_event_get_user_data(e);
    ui_nav_open_list(src);
}

static void format_sub(char *out, size_t cap, const ui_lib_t *lib)
{
    if (out == NULL || cap == 0) return;
    if (lib == NULL) {
        out[0] = 0;
        return;
    }
    switch (lib->state) {
    case UI_LIB_READY: {
        uint32_t n = lib->total > 0 ? lib->total : lib->count;
        snprintf(out, cap, "%" PRIu32 " 首", n);
        break;
    }
    case UI_LIB_LOADING:
        if (lib->total > 0 && lib->count > 0) {
            snprintf(out, cap, "载入中 %" PRIu32 "/%" PRIu32, lib->count, lib->total);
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

static void format_daily_header(char *out, size_t cap, const ui_lib_t *lib)
{
    char sub[32];
    format_sub(sub, sizeof(sub), lib);
    snprintf(out, cap, "每日推荐 · %s", sub);
}

static void format_preview(char *out, size_t cap, ui_source_t src, int idx, const char *fallback)
{
    if (out == NULL || cap == 0) return;
    const ui_model_t *m = ui_model();
    if ((unsigned)src < UI_SRC_COUNT && idx >= 0 && (uint32_t)idx < m->libs[src].count) {
        ui_lib_row_t row;
        if (ui_ctl_lib_row_ex(src, idx, &row) && row.valid && row.name[0] != 0) {
            char nb[64];
            char ab[40];
            ui_text_cut(nb, sizeof(nb), row.name, 14);
            ui_text_cut(ab, sizeof(ab), row.artist, 8);
            if (ab[0] != 0) {
                snprintf(out, cap, "♪ %s · %s", nb, ab);
            } else {
                snprintf(out, cap, "♪ %s", nb);
            }
            return;
        }
    }
    snprintf(out, cap, "%s", fallback != NULL ? fallback : "");
}

/* ==================== 大号矢量日期组件 ==================== */

static void date_create(home_date_t *d, lv_obj_t *box, int inner_w,
                        int month_y, int div_y, int dig_y, int dig_w, int dig_h, int fallback_px,
                        uint32_t month_color, uint32_t fg, uint32_t bg_top, uint32_t bg_bot)
{
    memset(d, 0, sizeof(*d));
    d->dig_w = dig_w;
    d->dig_h = dig_h;
    d->fg = fg;
    d->bg_top = bg_top;
    d->bg_bot = bg_bot;
    d->c_month = -1;
    d->c_day = -1;

    d->month_lb = ui_util_label(box, month_color, "");
    lv_obj_set_pos(d->month_lb, 0, month_y);
    lv_obj_set_size(d->month_lb, inner_w, LINE_H);
    lv_obj_set_style_text_align(d->month_lb, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *bar = lv_obj_create(box);
    ui_util_set_inert(bar);
    ui_util_plain_obj(bar);
    lv_obj_set_size(bar, 36, 2);
    lv_obj_set_pos(bar, (inner_w - 36) / 2, div_y);
    lv_obj_set_style_radius(bar, 1, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_MC_PRIMARY), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    int dx = (inner_w - dig_w) / 2;
    d->digits_cv = ui_util_digits_create(box, dig_w, dig_h, dx, dig_y, 1, fg, bg_top, bg_bot);
    lv_obj_set_hidden(d->digits_cv, true);

    int fx = (inner_w - fallback_px) / 2;
    int fy = dig_y + (dig_h - fallback_px) / 2;
    d->fallback_cv = ui_util_img_create(box, &ui_img_calendar, fg, fx, fy);
    lv_obj_set_hidden(d->fallback_cv, false);
}

static void date_refresh(home_date_t *d, const ui_sys_t *sys)
{
    if (d == NULL || sys == NULL) return;
    int mon = (int)sys->month;
    int day = (int)sys->day;
    bool valid = (mon >= 1 && mon <= 12 && day >= 1 && day <= 31);
    int eff_m = valid ? mon : 0;
    int eff_d = valid ? day : 0;
    if (eff_m == d->c_month && eff_d == d->c_day) return;
    d->c_month = eff_m;
    d->c_day = eff_d;

    if (valid) {
        char mbuf[16];
        snprintf(mbuf, sizeof(mbuf), "%d月", mon);
        ui_util_set_text_if_changed(d->month_lb, d->c_month_txt, sizeof(d->c_month_txt), mbuf);
        ui_util_digits_redraw(d->digits_cv, d->dig_w, d->dig_h, day, d->fg, d->bg_top, d->bg_bot);
        lv_obj_set_hidden(d->fallback_cv, true);
        lv_obj_set_hidden(d->digits_cv, false);
    } else {
        ui_util_set_text_if_changed(d->month_lb, d->c_month_txt, sizeof(d->c_month_txt), "今日");
        lv_obj_set_hidden(d->digits_cv, true);
        lv_obj_set_hidden(d->fallback_cv, false);
    }
}

/* ==================== 方屏圆角卡片与交互构建 ==================== */

static void card_press_cb(lv_event_t *e)
{
    lv_obj_t *card = (lv_obj_t *)lv_event_get_user_data(e);
    if (card == NULL) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *cv = lv_obj_get_child_count(card) > 0 ? lv_obj_get_child(card, 0) : NULL;   /* 第一个子对象 = 底色画布 */
    if (code == LV_EVENT_PRESSED) {
        lv_obj_add_state(card, LV_STATE_PRESSED);
        if (cv != NULL) lv_obj_set_style_opa(cv, LV_OPA_40, 0);       /* 画布变淡, 透出卡片按压态的底色 */
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_remove_state(card, LV_STATE_PRESSED);
        if (cv != NULL) lv_obj_set_style_opa(cv, LV_OPA_COVER, 0);
    }
}

/* 卡片右上角的装饰箭头: 现成的透明位图(Lucide chevron-right), 直接叠在抖动渐变画布上, 边缘按透明度混合。
 * (x, y) 是箭头 em 框在卡片里的位置 */
static lv_obj_t *make_chevron(lv_obj_t *card, int x, int y, uint32_t fg)
{
    return ui_util_img_create(card, &ui_img_chevron_right, fg, x, y);
}

/* 卡片底色: 不用 LVGL 的渐变。这块屏是 16 位色, LVGL 的软件渲染器画渐变不做抖动, 颜色范围小的渐变会量化成几条平的色带
 * (2026-11-30 用户在真机上看到"渐变像是多个色块")。改成一块 RGB565 画布(缓冲在 PSRAM), 每个像素在 8 位精度上算颜色、
 * 加 8×8 有序抖动再量化(ui_dither.c, 有宿主测试)。画布比卡片小 1px, 四个圆角外填页面底色, 卡片自己的 1px 描边露在外面。
 * 主页不滚动、不做动画, 多出来的三张画布只在重绘主页时搬一次。缓冲申请不到就退回 LVGL 的渐变(会有色带, 但能用) */
static void attach_dither_bg(lv_obj_t *card, int w, int h, uint32_t c0, uint32_t c1)
{
    int cw = w - 2, ch = h - 2;
    if (cw <= 0 || ch <= 0) return;
    uint16_t *buf = lv_malloc((size_t)cw * (size_t)ch * sizeof(uint16_t));
    if (buf == NULL) {
        s_card_canvas_missing = 1;
        return;
    }
    lv_obj_t *cv = lv_canvas_create(card);
    ui_util_set_inert(cv);
    lv_obj_set_pos(cv, 1, 1);
    lv_obj_set_size(cv, cw, ch);
    lv_obj_set_style_border_width(cv, 0, 0);
    lv_obj_set_style_pad_all(cv, 0, 0);
    lv_obj_set_style_radius(cv, 0, 0);
    lv_canvas_set_buffer(cv, buf, cw, ch, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_user_data(cv, buf);
    ui_dither_vgradient(buf, cw, ch, cw, c0, c1, HOME_RADIUS - 1, UI_MC_BG);
}

static lv_obj_t *make_card(lv_obj_t *root, int idx, int x, int y, int w, int h,
                           uint32_t c0, uint32_t c1, uint32_t bdr,
                           uint32_t press_c0, uint32_t press_c1)
{
    (void)idx;
    lv_obj_t *card = lv_obj_create(root);
    ui_util_set_inert(card);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_radius(card, HOME_RADIUS, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(c0), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(press_c0), LV_STATE_PRESSED);     /* 按压时透出来的底色 */
    (void)press_c1;
    lv_obj_set_style_border_color(card, lv_color_hex(bdr), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
    attach_dither_bg(card, w, h, c0, c1);
    return card;
}

static lv_obj_t *make_sub_card(lv_obj_t *root, int idx, int x, ui_source_t src,
                               const lv_image_dsc_t *icon, uint32_t c0, uint32_t c1, uint32_t bdr,
                               uint32_t p0, uint32_t p1,
                               uint32_t bdg_bg, uint32_t bdg_bdr, uint32_t ico_fg,
                               uint32_t chev_fg, uint32_t sub_color,
                               lv_obj_t **out_sub_lb)
{
    lv_obj_t *card = make_card(root, idx, x, SUB_Y, SUB_W, SUB_H, c0, c1, bdr, p0, p1);

    /* 左上 60×60 圆形图标徽章(内含 40×40 的现成图标) */
    lv_obj_t *badge = lv_obj_create(card);
    ui_util_set_inert(badge);
    lv_obj_set_pos(badge, SUB_PAD_IN, SUB_BADGE_Y);
    lv_obj_set_size(badge, SUB_BADGE_SZ, SUB_BADGE_SZ);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(bdg_bg), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(badge, lv_color_hex(bdg_bdr), 0);
    lv_obj_set_style_border_width(badge, 1, 0);
    lv_obj_set_style_shadow_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    lv_obj_set_scrollbar_mode(badge, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *img = ui_util_img_create(badge, icon, ico_fg, 0, 0);
    lv_obj_center(img);

    /* 右上装饰箭头 */
    (void)make_chevron(card, SUB_CHEV_X, SUB_CHEV_Y, chev_fg);

    /* 下半部左对齐标题与副文案(屏幕 y=356..417, 避开音量竖条与文字提示条) */
    lv_obj_t *title = ui_util_label(card, UI_MC_TEXT, ui_source_title(src));
    lv_obj_set_pos(title, SUB_PAD_IN, SUB_TITLE_Y);
    lv_obj_set_size(title, SUB_TXT_W, LINE_H);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t *sub = ui_util_label(card, sub_color, "");
    lv_obj_set_pos(sub, SUB_PAD_IN, SUB_SUB_Y);
    lv_obj_set_size(sub, SUB_TXT_W, LINE_H);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);
    if (out_sub_lb != NULL) *out_sub_lb = sub;

    return card;
}

static void make_hit_zone(lv_obj_t *root, int x, int y, int w, int h,
                          ui_source_t src, lv_obj_t *card)
{
    lv_obj_t *hit = lv_button_create(root);
    lv_obj_set_pos(hit, x, y);
    lv_obj_set_size(hit, w, h);
    ui_util_plain_obj(hit);
    lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_scrollbar_mode(hit, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(hit, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)src);
    lv_obj_add_event_cb(hit, card_press_cb, LV_EVENT_PRESSED, card);
    lv_obj_add_event_cb(hit, card_press_cb, LV_EVENT_RELEASED, card);
    lv_obj_add_event_cb(hit, card_press_cb, LV_EVENT_PRESS_LOST, card);
}

/* ==================== 页面生命周期 ==================== */

static void home_create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;

    /* ---- 1. 顶部通栏主卡: 每日推荐 (12, 12, 436×214) ---- */
    lv_obj_t *hero = make_card(root, CARD_IDX_DAILY, HERO_X, HERO_Y, HERO_W, HERO_H,
                               UI_MC_HOME_HERO_TOP, UI_MC_HOME_HERO_BOT, UI_MC_HOME_HERO_BDR,
                               UI_MC_HOME_HERO_PTOP, UI_MC_HOME_HERO_PBOT);

    /* 左侧深酒红日期块(月份 + 红细条 + 64px 大号数字 / 未同步时 48×48 日历图标) */
    lv_obj_t *dbox = lv_obj_create(hero);
    ui_util_set_inert(dbox);
    lv_obj_set_pos(dbox, DATE_BOX_X, DATE_BOX_Y);
    lv_obj_set_size(dbox, DATE_BOX_W, DATE_BOX_H);
    lv_obj_set_style_radius(dbox, 16, 0);
    lv_obj_set_style_bg_color(dbox, lv_color_hex(UI_MC_DATE_BG), 0);
    lv_obj_set_style_bg_opa(dbox, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dbox, lv_color_hex(UI_MC_DATE_BDR), 0);
    lv_obj_set_style_border_width(dbox, 1, 0);
    lv_obj_set_style_shadow_width(dbox, 0, 0);
    lv_obj_set_style_pad_all(dbox, 0, 0);
    lv_obj_set_scrollbar_mode(dbox, LV_SCROLLBAR_MODE_OFF);
    date_create(&s_date, dbox, DATE_BOX_W - 2, 16, 50, 68, DATE_DIG_W, DATE_DIG_H, 48,
                UI_MC_ROSE_HI, UI_MC_WHITE, UI_MC_DATE_BG, UI_MC_DATE_BG);

    /* 右侧主标题 + 发丝分隔线 + 两行今日歌曲预告 */
    s_hero_hdr = ui_util_label(hero, UI_MC_WHITE, "每日推荐");
    lv_obj_set_pos(s_hero_hdr, HERO_TXT_X, 41);
    lv_obj_set_size(s_hero_hdr, HERO_TXT_W, LINE_H);
    lv_label_set_long_mode(s_hero_hdr, LV_LABEL_LONG_MODE_DOTS);

    (void)make_chevron(hero, HERO_CHEV_X, HERO_CHEV_Y, UI_MC_ROSE_HI);

    lv_obj_t *sep = lv_obj_create(hero);
    ui_util_set_inert(sep);
    ui_util_plain_obj(sep);
    lv_obj_set_pos(sep, HERO_TXT_X, 81);
    lv_obj_set_size(sep, HERO_TXT_W, 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(UI_MC_HOME_HERO_SEP), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_40, 0);

    s_hero_pre[0] = ui_util_label(hero, UI_MC_ROSE_HI, "");
    lv_obj_set_pos(s_hero_pre[0], HERO_TXT_X, 99);
    lv_obj_set_size(s_hero_pre[0], HERO_TXT_W, LINE_H);
    lv_label_set_long_mode(s_hero_pre[0], LV_LABEL_LONG_MODE_DOTS);

    s_hero_pre[1] = ui_util_label(hero, UI_MC_ROSE_LO, "");
    lv_obj_set_pos(s_hero_pre[1], HERO_TXT_X, 137);
    lv_obj_set_size(s_hero_pre[1], HERO_TXT_W, LINE_H);
    lv_label_set_long_mode(s_hero_pre[1], LV_LABEL_LONG_MODE_DOTS);

    /* ---- 2. 左下副卡: 热门歌曲 (12, 234, 214×214) ---- */
    lv_obj_t *hot = make_sub_card(root, CARD_IDX_HOT, SUB_L_X, UI_SRC_HOT, &ui_img_chart,
                                  UI_MC_HOME_HOT_TOP, UI_MC_HOME_HOT_BOT, UI_MC_HOME_HOT_EDGE,
                                  UI_MC_HOME_HOT_PRESS, UI_MC_HOME_HOT_PBOT,
                                  UI_MC_HOME_HOT_BDG, UI_MC_HOME_HOT_BDGB, UI_MC_ICON,
                                  UI_MC_CHEVRON, UI_MC_HOME_HOT_SUB,
                                  &s_hot_sub);

    /* ---- 3. 右下副卡: 我喜欢的音乐 (234, 234, 214×214) ---- */
    lv_obj_t *liked = make_sub_card(root, CARD_IDX_LIKED, SUB_R_X, UI_SRC_LIKED, &ui_img_heart,
                                    UI_MC_HOME_LIKED_TOP, UI_MC_HOME_LIKED_BOT, UI_MC_HOME_LIKED_EDG,
                                    UI_MC_HOME_LIKED_PRS, UI_MC_HOME_LIKED_PBT,
                                    UI_MC_HOME_LIKED_BDG, UI_MC_HOME_LIKED_BGB, UI_MC_PRIMARY,
                                    UI_MC_CHEVRON, UI_MC_HOME_LIKED_SUB,
                                    &s_liked_sub);

    /* ---- 4. 顶层三块透明点击热区(全屏无死区无重叠) ---- */
    make_hit_zone(root, 0, 0, UI_SCREEN_W, HIT_SPLIT_Y, UI_SRC_DAILY, hero);
    make_hit_zone(root, 0, HIT_SPLIT_Y, HIT_SPLIT_X, UI_SCREEN_H - HIT_SPLIT_Y, UI_SRC_HOT, hot);
    make_hit_zone(root, HIT_SPLIT_X, HIT_SPLIT_Y, UI_SCREEN_W - HIT_SPLIT_X,
                  UI_SCREEN_H - HIT_SPLIT_Y, UI_SRC_LIKED, liked);
}

static void home_refresh(void)
{
    const ui_model_t *m = ui_model();
    char buf[112];

    date_refresh(&s_date, &m->sys);

    format_daily_header(buf, sizeof(buf), &m->libs[UI_SRC_DAILY]);
    ui_util_set_text_if_changed(s_hero_hdr, c_hero_hdr, sizeof(c_hero_hdr), buf);

    format_sub(buf, sizeof(buf), &m->libs[UI_SRC_HOT]);
    ui_util_set_text_if_changed(s_hot_sub, c_hot_sub, sizeof(c_hot_sub), buf);

    format_sub(buf, sizeof(buf), &m->libs[UI_SRC_LIKED]);
    ui_util_set_text_if_changed(s_liked_sub, c_liked_sub, sizeof(c_liked_sub), buf);

    /* 每日推荐前两首预告: 歌数变更或每 2 秒检查一次(避免 200ms 轮询频繁查歌单) */
    bool need_pre = (m->libs[UI_SRC_DAILY].count != c_daily_count) ||
                    (c_hero_pre[0][0] == 0) ||
                    (lv_tick_elaps(c_preview_tick) > 2000u);
    if (need_pre) {
        c_daily_count = m->libs[UI_SRC_DAILY].count;
        c_preview_tick = lv_tick_get();
        format_preview(buf, sizeof(buf), UI_SRC_DAILY, 0, "根据你的听歌口味生成");
        ui_util_set_text_if_changed(s_hero_pre[0], c_hero_pre[0], sizeof(c_hero_pre[0]), buf);
        format_preview(buf, sizeof(buf), UI_SRC_DAILY, 1, "点击收听今日歌单");
        ui_util_set_text_if_changed(s_hero_pre[1], c_hero_pre[1], sizeof(c_hero_pre[1]), buf);
    }
}

const ui_sub_ops_t ui_sub_home = {
    .create = home_create,
    .refresh = home_refresh,
    .on_enter = NULL,
    .on_leave = NULL,
};
