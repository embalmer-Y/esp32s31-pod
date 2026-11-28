/*
 * ui_page_login.c —— 登录页(DESIGN.md §3.2 ②): 屏上一张二维码, 用网易云音乐 App 扫
 *
 *   标题 "网易云音乐" / 二维码(280×280 画布) / "请使用网易云音乐 App 扫码登录" / 状态行 /
 *   "刷新二维码"按钮(过期或出错时才出现)。
 * 同一个页面还承担几个没有二维码的状态: 没网、正在登录(开机时确认已存的登录态)、
 * 正在取码、登录成功(M3 的主页做出来之前, 先在这里显示昵称)。
 * 二维码的内容是网易云的登录地址 + key —— 位图由设备后端生成后放进数据模型
 * (ui_model.login_qr, 只在"等扫码 / 已扫码"时非空), 本页只负责画。
 * 屏是圆形的: 文案在 session_logic.c 里按"一行放得下"约束过。
 */
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define QR_CANVAS    280         /* 画布边长(像素, DESIGN.md §3.2) */
#define QR_MODULE_PX 6           /* 每模块 6 像素: 37 模块的码 222px, 四周各约 29px 白边(静区) */

#define Y_TITLE      28
#define Y_QR         56
#define Y_HINT       344
#define Y_STATUS     372         /* 有码时: 状态行在码和提示下面 */
#define Y_STATUS_MID 186         /* 没码时: 挪到屏幕中间 */
#define Y_BTN        398
#define Y_OK         150
#define Y_NICK       190

#define NICK_CHARS   12          /* 昵称一行最多显示几个字符, 超了加省略号 */

static lv_obj_t *s_canvas;
static void *s_canvas_buf;                  /* QR_CANVAS² × 2 字节, lv_malloc(落 PSRAM) */
static const uint8_t *s_qr_drawn;           /* 已经画进画布的位图(变更检测) */
static uint8_t s_qr_size_drawn;
static lv_obj_t *s_hint;
static lv_obj_t *s_status;
static lv_obj_t *s_btn;
static lv_obj_t *s_ok;
static lv_obj_t *s_nick;

static char c_msg[48];
static char c_nick[96];
static uint32_t c_msg_color = 0xFFFFFFFF;
static bool c_canvas_hidden = true;
static bool c_hint_hidden = true;
static bool c_btn_hidden = true;
static bool c_ok_hidden = true;
static bool c_nick_hidden = true;
static bool c_status_hidden = true;
static bool c_status_mid;

/* 位图变了(设备后端换了一张码 / 清空)才重画 */
static void draw_qr(const ui_model_t *m)
{
    if (m->login_qr == s_qr_drawn && m->login_qr_size == s_qr_size_drawn) return;
    s_qr_drawn = m->login_qr;
    s_qr_size_drawn = m->login_qr_size;
    if (s_canvas_buf == NULL) return;
    ui_qr_draw((uint16_t *)s_canvas_buf, QR_CANVAS, m->login_qr, (int)m->login_qr_size, QR_MODULE_PX);
    lv_obj_invalidate(s_canvas);
}

/* "你好，<昵称>": 昵称超过 NICK_CHARS 个字符时按字符边界截断并加省略号(昵称可能是 emoji) */
static void nick_line(char *out, size_t cap, const char *nick)
{
    size_t used = 0;
    int chars = 0;
    bool cut = false;
    for (const char *p = nick; *p; ) {
        size_t len = 1;
        unsigned char b = (unsigned char)*p;
        if (b >= 0xF0) len = 4;
        else if (b >= 0xE0) len = 3;
        else if (b >= 0xC0) len = 2;
        if (p[len - 1] == 0) break;                 /* 截断的多字节序列: 不要 */
        if (chars == NICK_CHARS) {                  /* 还有字符没放下 */
            cut = true;
            break;
        }
        if (used + len + 4 >= cap) break;
        memcpy(out + used, p, len);
        used += len;
        p += len;
        chars++;
    }
    if (cut) {
        used += (size_t)snprintf(out + used, cap - used, "…");   /* … 在 18px 字库里占 3 字节 */
    }
    out[used] = 0;
}

static void refresh_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    ui_ctl_login_refresh();
}

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;
    lv_obj_t *t = ui_util_label(root, UI_C_TEXT, "网易云音乐");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, Y_TITLE);

    s_canvas = lv_canvas_create(root);
    ui_util_set_inert(s_canvas);
    lv_obj_set_size(s_canvas, QR_CANVAS, QR_CANVAS);
    lv_obj_align(s_canvas, LV_ALIGN_TOP_MID, 0, Y_QR);
    lv_obj_set_style_border_width(s_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_canvas, 0, 0);
    lv_obj_set_style_radius(s_canvas, 0, 0);
    s_canvas_buf = lv_malloc((size_t)QR_CANVAS * QR_CANVAS * sizeof(uint16_t));
    if (s_canvas_buf != NULL) {
        ui_qr_draw((uint16_t *)s_canvas_buf, QR_CANVAS, NULL, 0, QR_MODULE_PX);   /* 先铺白 */
        lv_canvas_set_buffer(s_canvas, s_canvas_buf, QR_CANVAS, QR_CANVAS, LV_COLOR_FORMAT_RGB565);
    }

    s_hint = ui_util_label(root, UI_C_TEXT2, "请使用网易云音乐 App 扫码登录");
    lv_obj_align(s_hint, LV_ALIGN_TOP_MID, 0, Y_HINT);

    s_status = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, Y_STATUS_MID);

    s_btn = ui_util_button(root, "刷新二维码", 150, 44, refresh_clicked, NULL);
    lv_obj_align(s_btn, LV_ALIGN_TOP_MID, 0, Y_BTN);

    s_ok = ui_util_label(root, UI_C_TEXT, "登录成功");
    lv_obj_align(s_ok, LV_ALIGN_TOP_MID, 0, Y_OK);
    s_nick = ui_util_label(root, UI_C_PRIMARY, "");
    lv_obj_align(s_nick, LV_ALIGN_TOP_MID, 0, Y_NICK);

    /* 先全部藏起来, 由 refresh() 按状态显示 */
    lv_obj_set_hidden(s_canvas, true);
    lv_obj_set_hidden(s_hint, true);
    lv_obj_set_hidden(s_status, true);
    lv_obj_set_hidden(s_btn, true);
    lv_obj_set_hidden(s_ok, true);
    lv_obj_set_hidden(s_nick, true);
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    draw_qr(m);

    bool logged = (m->login == UI_LOGIN_LOGGED_IN);
    bool qr_on = (m->login == UI_LOGIN_WAIT_SCAN || m->login == UI_LOGIN_SCANNED);
    bool hint_on = qr_on || m->login == UI_LOGIN_GETTING_QR;

    ui_util_set_hidden_if_changed(s_canvas, &c_canvas_hidden, !qr_on);
    ui_util_set_hidden_if_changed(s_hint, &c_hint_hidden, !hint_on);
    ui_util_set_hidden_if_changed(s_btn, &c_btn_hidden, !(m->login_can_refresh && !logged));
    ui_util_set_hidden_if_changed(s_ok, &c_ok_hidden, !logged);
    ui_util_set_hidden_if_changed(s_nick, &c_nick_hidden, !logged);
    ui_util_set_hidden_if_changed(s_status, &c_status_hidden, logged);

    /* 状态行: 码(或提示)在屏幕上时在下面, 否则挪到屏幕中间 */
    bool mid = !hint_on;
    if (mid != c_status_mid) {
        c_status_mid = mid;
        lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, mid ? Y_STATUS_MID : Y_STATUS);
    }
    ui_util_set_text_if_changed(s_status, c_msg, sizeof(c_msg), m->login_msg);

    uint32_t color = UI_C_TEXT2;
    if (m->login == UI_LOGIN_SCANNED) color = UI_C_PRIMARY;          /* 已扫码: 红色提醒去手机上确认 */
    if (m->login == UI_LOGIN_ERROR || m->login == UI_LOGIN_EXPIRED || m->login == UI_LOGIN_BLOCKED ||
        m->login == UI_LOGIN_COOKIE_BAD) {
        color = m->login_can_refresh ? UI_C_PRIMARY : UI_C_TEXT2;    /* 要用户出手时才用红色 */
    }
    ui_util_set_text_color_if_changed(s_status, &c_msg_color, color);

    if (logged) {
        char line[96];
        nick_line(line, sizeof(line), m->login_nick);
        char hello[sizeof(line) + 16];
        snprintf(hello, sizeof(hello), "你好，%s", line);
        ui_util_set_text_if_changed(s_nick, c_nick, sizeof(c_nick), hello);
    }
}

const ui_page_ops_t ui_page_login = {
    .create = create,
    .refresh = refresh,
    .touch = NULL,
};
