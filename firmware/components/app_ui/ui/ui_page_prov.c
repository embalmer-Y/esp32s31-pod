/*
 * ui_page_prov.c —— 配网页(DESIGN.md §3.2 ①): 没有WiFi 凭据时告诉用户怎么用手机来配
 *
 *   标题 / 状态行 / 热点名 / 热点密码 / "手机连上热点后打开" / 地址 / 二维码 / 底部提示
 * 二维码的内容是 http://192.168.4.1(与下面写死的地址一致) —— 位图由设备后端生成后放进
 * 数据模型(ui_model.prov_qr), 本页只负责画。屏是圆形的: 状态行和底部提示都短(文案在
 * prov_logic.c 里按"一行放得下"约束过)。
 */
#include <stdio.h>
#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define QR_CANVAS   216          /* 画布边长(像素): 25 模块 × 8 像素 + 四周各 8 像素白边 */
#define QR_MODULE_PX 8           /* 每个模块几像素 */

static lv_obj_t *s_msg;
static lv_obj_t *s_ssid;
static lv_obj_t *s_pass;
static lv_obj_t *s_canvas;
static void *s_canvas_buf;                  /* QR_CANVAS² × 2 字节, lv_malloc(落 PSRAM) */
static const uint8_t *s_qr_drawn;           /* 已经画进画布的位图(变更检测) */
static uint8_t s_qr_size_drawn;
static char c_msg[72];
static char c_ssid[64];
static char c_pass[40];
static uint32_t c_msg_color = 0xFFFFFFFF;

/* 位图变了(设备后端换了一张码)才重画 */
static void draw_qr(const ui_model_t *m)
{
    if (m->prov.qr == s_qr_drawn && m->prov.qr_size == s_qr_size_drawn) return;
    s_qr_drawn = m->prov.qr;
    s_qr_size_drawn = m->prov.qr_size;
    if (s_canvas_buf == NULL) return;
    ui_qr_draw((uint16_t *)s_canvas_buf, QR_CANVAS, m->prov.qr, (int)m->prov.qr_size, QR_MODULE_PX);
    lv_obj_invalidate(s_canvas);
}

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;
    lv_obj_t *t = ui_util_label(root, UI_C_TEXT, "esp-pod");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 14);

    s_msg = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_msg, LV_ALIGN_TOP_MID, 0, 44);

    s_ssid = ui_util_label(root, UI_C_TEXT, "");
    lv_obj_align(s_ssid, LV_ALIGN_TOP_MID, 0, 76);

    s_pass = ui_util_label(root, UI_C_TEXT, "");
    lv_obj_align(s_pass, LV_ALIGN_TOP_MID, 0, 104);

    lv_obj_t *hint = ui_util_label(root, UI_C_TEXT2, "手机连上热点后打开");
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 140);

    lv_obj_t *url = ui_util_label(root, UI_C_PRIMARY, "http://192.168.4.1");
    lv_obj_align(url, LV_ALIGN_TOP_MID, 0, 168);

    s_canvas = lv_canvas_create(root);
    ui_util_set_inert(s_canvas);
    lv_obj_set_size(s_canvas, QR_CANVAS, QR_CANVAS);
    lv_obj_align(s_canvas, LV_ALIGN_TOP_MID, 0, 198);
    lv_obj_set_style_border_width(s_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_canvas, 0, 0);
    lv_obj_set_style_radius(s_canvas, 0, 0);
    s_canvas_buf = lv_malloc((size_t)QR_CANVAS * QR_CANVAS * sizeof(uint16_t));
    if (s_canvas_buf != NULL) {
        ui_qr_draw((uint16_t *)s_canvas_buf, QR_CANVAS, NULL, 0, QR_MODULE_PX);   /* 先铺白(与登录页一致) */
        lv_canvas_set_buffer(s_canvas, s_canvas_buf, QR_CANVAS, QR_CANVAS, LV_COLOR_FORMAT_RGB565);
    }

    lv_obj_t *foot = ui_util_label(root, UI_C_TEXT3, "成功后热点自动关闭");
    lv_obj_align(foot, LV_ALIGN_TOP_MID, 0, 420);
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    draw_qr(m);

    char line[80];
    snprintf(line, sizeof(line), "热点  %s", m->prov.ssid);
    ui_util_set_text_if_changed(s_ssid, c_ssid, sizeof(c_ssid), line);
    snprintf(line, sizeof(line), "密码  %s", m->prov.pass);
    ui_util_set_text_if_changed(s_pass, c_pass, sizeof(c_pass), line);

    ui_util_set_text_if_changed(s_msg, c_msg, sizeof(c_msg), m->prov.msg);
    uint32_t color = UI_C_TEXT2;
    if (m->prov.state == UI_PROV_FAILED) color = UI_C_PRIMARY;     /* 失败原因用红色 */
    if (m->prov.state == UI_PROV_SUCCESS) color = UI_C_TEXT;
    ui_util_set_text_color_if_changed(s_msg, &c_msg_color, color);
}

const ui_page_ops_t ui_page_prov = {
    .create = create,
    .refresh = refresh,
    .touch = NULL,
};
