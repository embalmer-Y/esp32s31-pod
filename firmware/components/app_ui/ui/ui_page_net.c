/*
 * ui_page_net.c —— 联网状态页(M1 临时页; M2 起这个位置是登录页, DESIGN.md §3.2 ②)
 *
 * 配网窗口关上之后、还没做登录页之前, 让屏幕上有个明确的"现在什么情况":
 * 已连接/正在连接、热点名、信号、IP、时间是否可信、电量、TF 卡。
 * 所有文字都做变更检测(ui_util_set_text_if_changed), 值不变不重画。
 */
#include <stdio.h>
#include "lvgl.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

static lv_obj_t *s_state;
static lv_obj_t *s_ssid;
static lv_obj_t *s_rssi;
static lv_obj_t *s_ip;
static lv_obj_t *s_time;
static lv_obj_t *s_batt;
static lv_obj_t *s_sd;
static char c_state[48];
static char c_ssid[48];
static char c_rssi[64];
static char c_ip[40];
static char c_time[32];
static char c_batt[32];
static char c_sd[32];
static uint32_t c_state_color = 0xFFFFFFFF;

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;
    lv_obj_t *t = ui_util_label(root, UI_C_TEXT, "esp-pod");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 48);

    s_state = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_state, LV_ALIGN_TOP_MID, 0, 92);

    s_ssid = ui_util_label(root, UI_C_TEXT, "");
    lv_obj_align(s_ssid, LV_ALIGN_TOP_MID, 0, 134);

    s_rssi = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_rssi, LV_ALIGN_TOP_MID, 0, 164);

    s_ip = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_ip, LV_ALIGN_TOP_MID, 0, 192);

    lv_obj_t *line = lv_obj_create(root);
    ui_util_set_inert(line);
    lv_obj_set_size(line, 280, 2);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 238);
    lv_obj_set_style_radius(line, 0, 0);
    lv_obj_set_style_bg_color(line, lv_color_hex(UI_C_LINE), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_pad_all(line, 0, 0);

    s_time = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, 256);

    s_batt = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_batt, LV_ALIGN_TOP_MID, 0, 286);

    s_sd = ui_util_label(root, UI_C_TEXT2, "");
    lv_obj_align(s_sd, LV_ALIGN_TOP_MID, 0, 316);

    lv_obj_t *foot = ui_util_label(root, UI_C_TEXT3, "登录功能在下一版");
    lv_obj_align(foot, LV_ALIGN_TOP_MID, 0, 386);
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();
    const char *state;
    uint32_t color;
    switch (m->net.state) {
        case UI_NET_UP:         state = "已连接 WiFi";   color = UI_C_PRIMARY; break;
        case UI_NET_CONNECTING: state = "正在连接 WiFi…"; color = UI_C_TEXT2;  break;
        default:                state = "WiFi 未配置";    color = UI_C_TEXT3;  break;
    }
    ui_util_set_text_if_changed(s_state, c_state, sizeof(c_state), state);
    ui_util_set_text_color_if_changed(s_state, &c_state_color, color);

    char line[80];
    snprintf(line, sizeof(line), "%s", (m->net.state == UI_NET_UP || m->net.state == UI_NET_CONNECTING) &&
                                       m->net.ssid[0] != 0 ? m->net.ssid : "");
    ui_util_set_text_if_changed(s_ssid, c_ssid, sizeof(c_ssid), line);

    if (m->net.state == UI_NET_UP && m->net.rssi != 127) {
        static const char *const grade[] = { "较弱", "一般", "较强", "很强" };
        int g = (m->net.rssi >= -55) ? 3 : (m->net.rssi >= -67) ? 2 : (m->net.rssi >= -78) ? 1 : 0;
        snprintf(line, sizeof(line), "信号 %d dBm(%s)", (int)m->net.rssi, grade[g]);
    } else {
        line[0] = 0;
    }
    ui_util_set_text_if_changed(s_rssi, c_rssi, sizeof(c_rssi), line);

    snprintf(line, sizeof(line), "%s", (m->net.state == UI_NET_UP && m->net.ip[0] != 0) ? m->net.ip : "");
    ui_util_set_text_if_changed(s_ip, c_ip, sizeof(c_ip), line);

    ui_util_set_text_if_changed(s_time, c_time, sizeof(c_time),
                                m->sys.time_synced ? "时间 已同步" : "时间 未同步");

    if (m->sys.battery_pct == 0xFF) {
        snprintf(line, sizeof(line), "电量 --");
    } else {
        snprintf(line, sizeof(line), "电量 %u%%", (unsigned)m->sys.battery_pct);
    }
    ui_util_set_text_if_changed(s_batt, c_batt, sizeof(c_batt), line);

    ui_util_set_text_if_changed(s_sd, c_sd, sizeof(c_sd), m->sys.sd_ok ? "TF 卡 已挂载" : "无 TF 卡");
}

const ui_page_ops_t ui_page_net = {
    .create = create,
    .refresh = refresh,
    .touch = NULL,
};
