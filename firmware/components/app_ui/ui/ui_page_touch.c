/*
 * ui_page_touch.c —— 触摸测试页(调试用; M0 的验证页, 平时不显示, CLI "page touch" 进入)
 *
 * 目的(DESIGN.md §10 M0 完成标志: "开机出画面, 手指点得动"): 一次性验证四样东西 ——
 *   1. 屏幕能出画面、中文字库渲染正常;
 *   2. 触摸芯片能报点、坐标范围合理;
 *   3. 触摸坐标 → 屏幕坐标的方向对不对: 红点应出现在手指正下方;
 *   4. 画面方向: 九个靶点标了方位("左上"应真的在左上角)。
 * 屏是圆形的 460×460, 四角不可见, 所以内容收在中央; 靶点位置都在可视区内。
 * 松手后红点留在最后位置(变灰), 方便一个人操作完再抬头看。
 */
#include <stdio.h>
#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

/* 3×3 靶点中心(屏中心 (230,230), 半径 230) */
static const int16_t GRID_X[3] = { 125, 230, 335 };
static const int16_t GRID_Y[3] = { 158, 240, 322 };
#define TARGET_R   30
#define DOT_R      20

static const char *const GRID_NAME[9] = {
    "左上", "中上", "右上",
    "左",   "中",   "右",
    "左下", "中下", "右下",
};

static lv_obj_t *s_dot;            /* 跟随手指的红点 */
static lv_obj_t *s_dot_rest;       /* 松手后留在最后位置的灰点 */
static lv_obj_t *s_coord;
static lv_obj_t *s_status;
static lv_obj_t *s_targets[9];
static bool s_lit[9];
static bool s_down;
static char c_coord[48];
static char c_status[96];

static int hit_target(int x, int y)
{
    for (int i = 0; i < 9; i++) {
        int dx = x - GRID_X[i % 3];
        int dy = y - GRID_Y[i / 3];
        if (dx * dx + dy * dy <= TARGET_R * TARGET_R) return i;
    }
    return -1;
}

static void set_lit(int i, bool lit)
{
    if (i < 0 || s_lit[i] == lit) return;
    s_lit[i] = lit;
    lv_obj_set_style_border_color(s_targets[i], lv_color_hex(lit ? UI_C_PRIMARY : UI_C_TEXT3), 0);
    lv_obj_set_style_bg_color(s_targets[i], lv_color_hex(lit ? UI_C_PRIMARY : UI_C_CARD), 0);
}

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;
    lv_obj_t *title = ui_util_label(root, UI_C_TEXT, "esp-pod");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 36);

    lv_obj_t *sub = ui_util_label(root, UI_C_TEXT2, "触摸测试(调试页)");
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 64);

    for (int i = 0; i < 9; i++) {
        int cx = GRID_X[i % 3], cy = GRID_Y[i / 3];
        lv_obj_t *t = lv_obj_create(root);
        ui_util_set_inert(t);
        lv_obj_set_size(t, TARGET_R * 2, TARGET_R * 2);
        lv_obj_set_pos(t, cx - TARGET_R, cy - TARGET_R);
        lv_obj_set_style_radius(t, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(t, lv_color_hex(UI_C_CARD), 0);
        lv_obj_set_style_border_width(t, 2, 0);
        lv_obj_set_style_border_color(t, lv_color_hex(UI_C_TEXT3), 0);
        lv_obj_set_style_pad_all(t, 0, 0);
        lv_obj_t *name = ui_util_label(t, UI_C_TEXT, GRID_NAME[i]);
        lv_obj_center(name);
        s_targets[i] = t;
    }

    s_dot_rest = lv_obj_create(root);
    ui_util_set_inert(s_dot_rest);
    lv_obj_set_size(s_dot_rest, DOT_R * 2, DOT_R * 2);
    lv_obj_set_style_radius(s_dot_rest, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot_rest, lv_color_hex(UI_C_TEXT2), 0);
    lv_obj_set_style_border_width(s_dot_rest, 0, 0);
    lv_obj_set_style_pad_all(s_dot_rest, 0, 0);
    lv_obj_set_hidden(s_dot_rest, true);

    s_dot = lv_obj_create(root);
    ui_util_set_inert(s_dot);
    lv_obj_set_size(s_dot, DOT_R * 2, DOT_R * 2);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(UI_C_PRIMARY), 0);
    lv_obj_set_style_border_width(s_dot, 0, 0);
    lv_obj_set_style_pad_all(s_dot, 0, 0);
    lv_obj_set_hidden(s_dot, true);

    s_coord = ui_util_label(root, UI_C_TEXT2, "请用手指按住屏幕拖动");
    lv_obj_align(s_coord, LV_ALIGN_TOP_MID, 0, 362);

    s_status = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 392);
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    char batt[12];
    if (m->sys.battery_pct == 0xFF) {
        snprintf(batt, sizeof(batt), "--");
    } else {
        snprintf(batt, sizeof(batt), "%u", (unsigned)m->sys.battery_pct);
    }
    static const char *const net_name[] = { "WiFi 未配置", "WiFi 连接中", "WiFi 已连接" };
    char line[96];
    snprintf(line, sizeof(line), "电量 %s%%  %s  %s", batt,
             net_name[m->net.state <= UI_NET_UP ? m->net.state : UI_NET_OFF],
             m->sys.sd_ok ? "SD 已挂载" : "无 SD 卡");
    ui_util_set_text_if_changed(s_status, c_status, sizeof(c_status), line);
}

static void touch(bool pressed, int x, int y)
{
    if (pressed) {
        lv_obj_set_pos(s_dot, x - DOT_R, y - DOT_R);
        lv_obj_set_hidden(s_dot, false);
        lv_obj_move_foreground(s_dot);
        char line[48];
        snprintf(line, sizeof(line), "触摸 (%d, %d)", x, y);
        ui_util_set_text_if_changed(s_coord, c_coord, sizeof(c_coord), line);
        int hit = hit_target(x, y);
        for (int i = 0; i < 9; i++) set_lit(i, i == hit);
        s_down = true;
    } else if (s_down) {
        /* 松手: 红点消失, 灰点留在最后位置 */
        lv_obj_set_hidden(s_dot, true);
        lv_obj_set_pos(s_dot_rest, x - DOT_R, y - DOT_R);
        lv_obj_set_hidden(s_dot_rest, false);
        char line[48];
        snprintf(line, sizeof(line), "最后触摸 (%d, %d)", x, y);
        ui_util_set_text_if_changed(s_coord, c_coord, sizeof(c_coord), line);
        for (int i = 0; i < 9; i++) set_lit(i, false);
        s_down = false;
    }
}

const ui_page_ops_t ui_page_touch_test = {
    .create = create,
    .refresh = refresh,
    .touch = touch,
};
