/*
 * ui_port_esp.c —— ui_model.h 的设备后端(L5 装配层实现)
 *
 * 搬自 esp-cube main/ui_port_esp.c(2026-11-28), 保留: 模型快照 + 事件总线订阅 + 触摸输入
 * 设备 + 音量/亮度控制。去掉电台/蓝牙/AI/表情/助理相关(DESIGN.md §7.1: "触摸接入 LVGL:
 * 只抄这一段")。M1 新增: 配网窗口事件 → 快照(热点名/密码/状态) + 生成配网页地址的二维码;
 * 每秒采集 WiFi 链路信息(热点名/信号/IP); 当前页面由 main/flow.c 决定并经本文件写入。
 *
 * 职责(契约见 app_ui/ui/ui_model.h):
 *   - 订阅事件总线 → 更新快照; int/bool/枚举字段按原子读写;
 *   - 【字符串与二维码指针】的写入与 LVGL 任务互斥: UI 起来之后必须持 LVGL 锁 —— 但事件
 *     回调所在的任务不能被渲染阻塞, 所以只用"拿不到就等下一次"的不等待锁;
 *   - ui_ctl_* 控制 → 转发 audio_mixer / drv_display;
 *   - 熄屏 / 亮屏(底部按键长按): 面板关显示 + 停 LVGL 节拍, 触摸不再响应;
 *   - 触摸轮询: 每 16ms 读一次 CST820, 喂给 LVGL 输入设备, 同时喂给页面层画跟随圆点。
 *
 * 快照单写者: 本文件。UI 任务只读轮询。
 */
#include "ui_model.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "cubecore.h"
#include "pod_events.h"
#include "audio_mixer.h"
#include "app_board.h"
#include "app_net.h"
#include "app_storage.h"
#include "app_ui.h"
#include "app_prov_web.h"
#include "app_session.h"
#include "ncm_library.h"
#include "app_player.h"
#include "drv_display.h"
#include "drv_touch.h"
#include "drv_board.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "app_settings.h"
#include "ui_port_esp.h"

static const char *TAG = "uiport";

static ui_model_t s_model;                 /* 单写者快照(本文件) */
static volatile bool s_ui_ready;           /* LVGL 已启动: 之后写字符串要持锁 */
static volatile bool s_screen_off;         /* 熄屏中: 不刷屏、不碰触摸 */

#define SCREEN_ON_SETTLE_MS 50             /* 开显示之后等这么久再整屏重画(面板要一点时间才收像素) */

static esp_err_t screen_apply(bool off);

/* 配网页地址的二维码: 模块位图(1 位/模块), PSRAM 懒分配 */
static uint8_t *s_qr_bits;
static uint8_t s_qr_size;

/* ---- 快照写入(字符串与 LVGL 任务互斥) ----
 * UI 没起来之前没有并发读者, 直接写; 起来之后只在不等待的情况下抢锁, 抢不到就放弃这一笔
 * (调用方多半会再来: 事件会重发、链路信息每秒刷新) */
static bool lock_model(void)
{
    return !s_ui_ready || lvgl_port_lock(0);
}

static void unlock_model(void)
{
    if (s_ui_ready) lvgl_port_unlock();
}

/* 模型里的字符串字段: 按字符边界截断(歌名、歌手、昵称是 UTF-8, 按字节截会留下半个字符) */
static void copy_str(char *dst, size_t cap, const char *src)
{
    (void)cube_utf8_copy(dst, cap, src);
}

/* 界面契约里的登录状态与事件总线上的必须是同一套数值(转成 int 比较: 不同枚举类型直接比较
 * 会被编译器警告) */
#define UI_SAME(a, b) ((int)(a) == (int)(b))
_Static_assert(UI_SAME(UI_LOGIN_OFFLINE, CUBE_LOGIN_OFFLINE) && UI_SAME(UI_LOGIN_CHECKING, CUBE_LOGIN_CHECKING) &&
               UI_SAME(UI_LOGIN_LOGGED_IN, CUBE_LOGIN_LOGGED_IN) &&
               UI_SAME(UI_LOGIN_GETTING_QR, CUBE_LOGIN_GETTING_QR) &&
               UI_SAME(UI_LOGIN_WAIT_SCAN, CUBE_LOGIN_WAIT_SCAN) && UI_SAME(UI_LOGIN_SCANNED, CUBE_LOGIN_SCANNED) &&
               UI_SAME(UI_LOGIN_EXPIRED, CUBE_LOGIN_EXPIRED) &&
               UI_SAME(UI_LOGIN_CONFIRMING, CUBE_LOGIN_CONFIRMING) && UI_SAME(UI_LOGIN_ERROR, CUBE_LOGIN_ERROR) &&
               UI_SAME(UI_LOGIN_BLOCKED, CUBE_LOGIN_BLOCKED) &&
               UI_SAME(UI_LOGIN_COOKIE_BAD, CUBE_LOGIN_COOKIE_BAD),
               "ui_login_state_t 与 cube_login_state_t 的数值必须一致");
#undef UI_SAME

/* M3: 歌单 / 播放器 / 提示的枚举同样要和事件总线上的数值一致 */
#define UI_SAME(a, b) ((int)(a) == (int)(b))
_Static_assert(UI_SAME(UI_LIB_NONE, CUBE_LIB_NONE) && UI_SAME(UI_LIB_LOADING, CUBE_LIB_LOADING) &&
               UI_SAME(UI_LIB_READY, CUBE_LIB_READY) && UI_SAME(UI_LIB_EMPTY, CUBE_LIB_EMPTY) &&
               UI_SAME(UI_LIB_ERROR, CUBE_LIB_ERROR),
               "ui_lib_state_t 与 cube_lib_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_PLAYER_IDLE, CUBE_PLAYER_IDLE) && UI_SAME(UI_PLAYER_LOADING, CUBE_PLAYER_LOADING) &&
               UI_SAME(UI_PLAYER_PLAYING, CUBE_PLAYER_PLAYING) && UI_SAME(UI_PLAYER_PAUSED, CUBE_PLAYER_PAUSED),
               "ui_player_state_t 与 cube_player_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_TOAST_NONE, CUBE_PLAYER_TOAST_NONE) && UI_SAME(UI_TOAST_SKIP, CUBE_PLAYER_TOAST_SKIP) &&
               UI_SAME(UI_TOAST_NET, CUBE_PLAYER_TOAST_NET) &&
               UI_SAME(UI_TOAST_ALL_SKIP, CUBE_PLAYER_TOAST_ALL_SKIP) &&
               UI_SAME(UI_TOAST_TRIAL, CUBE_PLAYER_TOAST_TRIAL),
               "ui_toast_t 与 cube_player_toast_t 的数值必须一致");
#undef UI_SAME

static bool s_login_dirty = true;          /* 登录快照还没同步进模型 */
static bool s_lib_dirty = true;            /* 歌单快照还没同步进模型 */

/* 把登录态组件的快照整体抄进模型(状态 / 文案 / 昵称 / 二维码)。登录事件只在状态变化时发
 * 一次, 丢一条屏幕就会停在旧状态上, 所以: 事件里允许短暂等锁; 等不到就留着 dirty,
 * 由 1 秒节拍再抄一遍 */
static void sync_login(bool can_wait)
{
    uint8_t state = app_session_state();
    const uint8_t *bits = NULL;
    uint8_t qrn = 0;
    app_session_qr(&bits, &qrn);
    bool qr_on = (state == CUBE_LOGIN_WAIT_SCAN || state == CUBE_LOGIN_SCANNED);
    if (!(can_wait ? (!s_ui_ready || lvgl_port_lock(pdMS_TO_TICKS(200))) : lock_model())) return;
    s_model.login = (ui_login_state_t)state;
    s_model.login_can_refresh = app_session_can_refresh();
    app_session_state_text(s_model.login_msg, sizeof(s_model.login_msg));
    copy_str(s_model.login_nick, sizeof(s_model.login_nick), app_session_nickname());
    s_model.login_uid = app_session_uid();
    s_model.login_qr = qr_on ? bits : NULL;
    s_model.login_qr_size = qrn;
    unlock_model();
    s_login_dirty = false;
}

/* 歌单的标量和名字抄进模型(歌名不进模型: 页面按序号经 ui_ctl_lib_row 向歌单组件要)。
 * 本函数在 ncm 任务(发事件的那一个)或定时器任务里被调: 读 app_ncm 的只读接口 */
static void sync_library(bool can_wait)
{
    if (!(can_wait ? (!s_ui_ready || lvgl_port_lock(pdMS_TO_TICKS(200))) : lock_model())) return;
    s_model.lib_state = (ui_lib_state_t)app_ncm_lib_state();
    s_model.lib_count = (uint32_t)app_ncm_lib_count();
    const ncm_playlist_t *pl = app_ncm_lib_playlist();
    copy_str(s_model.lib_name, sizeof(s_model.lib_name), pl != NULL ? pl->name : "");
    unlock_model();
    s_lib_dirty = false;
}

/* 播放器的标量抄进模型(便宜, 每次节拍都抄; 事件只负责把提示及时送到) */
static void sync_player(void)
{
    s_model.player_state = app_player_state();
    s_model.player_index = app_player_index();
}

/* 生成配网页地址的二维码位图(DESIGN.md §5.1: 屏上的二维码指向 http://192.168.4.1)。
 * 位序与 ui_model.h 的约定一致: 模块 (x, y) → 第 (y*n+x)/8 字节的第 7-(y*n+x)%8 位 */
static void make_prov_qr(void)
{
    uint8_t *bits = cube_psram_static((void **)&s_qr_bits, 512);
    if (bits == NULL) return;
    uint8_t n = 0;
    if (!cube_qr_encode(app_prov_web_url(), bits, 512, &n)) {
        ESP_LOGE(TAG, "qrcode encode failed for provisioning url");
        return;
    }
    s_qr_size = n;
    ESP_LOGI(TAG, "provisioning QR: %dx%d modules (%s)", n, n, app_prov_web_url());
}

/* ---- 事件回调(发布者任务上下文: 只改标量或短小字符串, 不阻塞) ---- */
static void port_evt_cb(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    switch (id) {
    case CUBE_EVT_VOLUME_CHANGED:
        if (data != NULL && len == sizeof(int)) s_model.volume = *(const int *)data;
        break;
    case CUBE_EVT_BATTERY:
        if (data != NULL && len == sizeof(cube_battery_t)) {
            const cube_battery_t *b = (const cube_battery_t *)data;
            s_model.battery_pct = b->percent;
            s_model.battery_state = b->state;
        }
        break;
    case CUBE_EVT_WIFI_CONNECTED:
        s_model.net = UI_NET_UP;
        break;
    case CUBE_EVT_WIFI_DISCONNECTED:
        /* 开/关热点也会产生一次断开通知: 已有凭据的设备此时是"正在重连" */
        if (s_model.net != UI_NET_OFF) s_model.net = UI_NET_CONNECTING;
        break;
    case CUBE_EVT_SD_READY:
        s_model.sd_ok = true;
        break;
    case CUBE_EVT_PROV: {
        const cube_prov_evt_t *e = (const cube_prov_evt_t *)data;
        if (data == NULL || len != sizeof(*e)) break;
        if (e->state == CUBE_PROV_STOPPED) {
            if (lock_model()) {
                s_model.prov_state = UI_PROV_STOPPED;
                s_model.prov_msg[0] = 0;
                s_model.prov_qr = NULL;
                unlock_model();
            }
            break;
        }
        /* 窗口开着: 取热点名/密码(显示在屏上的一次性信息), 首次顺手生成二维码 */
        app_prov_web_ap_t ap;
        char ssid[33] = "";
        char pass[12] = "";
        if (app_prov_web_ap_info(&ap)) {
            copy_str(ssid, sizeof(ssid), ap.ssid);
            copy_str(pass, sizeof(pass), ap.password);
        }
        if (s_qr_bits == NULL) make_prov_qr();
        if (lock_model()) {
            s_model.prov_state = (ui_prov_state_t)e->state;
            copy_str(s_model.prov_ssid, sizeof(s_model.prov_ssid), ssid);
            copy_str(s_model.prov_pass, sizeof(s_model.prov_pass), pass);
            copy_str(s_model.prov_msg, sizeof(s_model.prov_msg), e->msg);
            s_model.prov_qr = s_qr_bits;
            s_model.prov_qr_size = s_qr_size;
            unlock_model();
        }
        break;
    }
    case CUBE_EVT_LOGIN:
        if (data == NULL || len != sizeof(cube_login_evt_t)) break;
        sync_login(true);
        break;
    case CUBE_EVT_LIBRARY:
        /* 歌单的总数只在事件里带着(载入中就知道一共多少首) */
        if (data == NULL || len != sizeof(cube_library_evt_t)) break;
        s_model.lib_total = ((const cube_library_evt_t *)data)->total;
        sync_library(true);
        break;
    case CUBE_EVT_PLAYER:
        if (data == NULL || len != sizeof(cube_player_evt_t)) break;
        sync_player();
        if (((const cube_player_evt_t *)data)->toast != CUBE_PLAYER_TOAST_NONE) {
            s_model.toast = (ui_toast_t)((const cube_player_evt_t *)data)->toast;
            s_model.toast_seq++;             /* 页面看到序号变了就重新显示 2 秒 */
        }
        break;
    default:
        break;
    }
}

/* ---- 1s 节拍(esp_timer 任务上下文): 轮询没有事件可依赖的状态 ---- */
static void port_tick_cb(void *arg)
{
    (void)arg;
    s_model.sd_ok = app_storage_ok();
    if (s_model.net != UI_NET_OFF && !app_net_is_up()) {
        s_model.net = UI_NET_CONNECTING;
    }
    s_model.time_synced = app_board_time_synced();

    /* 登录 / 歌单快照: 上次没抄成(等不到锁)的在这里补 */
    if (s_login_dirty) sync_login(false);
    if (s_lib_dirty) sync_library(false);
    sync_player();

    /* WiFi 链路信息: 只在联网状态页用得到才读(WiFi 驱动的查询放在定时器任务里, 越少越好) */
    if (s_model.net != UI_NET_OFF) {
        app_net_link_t link;
        (void)app_net_link_info(&link);
        if (lock_model()) {
            copy_str(s_model.net_ssid, sizeof(s_model.net_ssid), link.ssid);
            s_model.net_rssi = link.rssi;
            copy_str(s_model.net_ip, sizeof(s_model.net_ip), link.ip);
            unlock_model();
        }
    }
}

/* ---- 初始化(main 在 app_ui_start 之前调用) ---- */
esp_err_t ui_port_init(void)
{
    memset(&s_model, 0, sizeof(s_model));
    s_model.volume = audio_mixer_get_master_volume();
    s_model.brightness = app_settings_brightness();
    s_model.battery_pct = 0xFF;
    s_model.net = app_net_has_credentials() ? UI_NET_CONNECTING : UI_NET_OFF;
    s_model.page = UI_PAGE_NET;
    s_model.net_rssi = 127;

    cube_battery_t b;
    if (app_board_battery(&b)) {
        s_model.battery_pct = b.percent;
        s_model.battery_state = b.state;
    }
    s_model.sd_ok = app_storage_ok();
    s_model.time_synced = app_board_time_synced();

    esp_err_t err = cube_event_subscribe(port_evt_cb, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "evt subscribe: %s", esp_err_to_name(err));
        return err;
    }
    esp_timer_handle_t tick;
    const esp_timer_create_args_t ta = {
        .name = "uiport_tick", .callback = port_tick_cb,
    };
    err = esp_timer_create(&ta, &tick);
    if (err == ESP_OK) err = esp_timer_start_periodic(tick, 1000000);
    if (err != ESP_OK) ESP_LOGW(TAG, "tick timer: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "ui_port ready (vol=%d net=%d)", s_model.volume, (int)s_model.net);
    return err;
}

/* ---- 页面与 UI 就绪(装配层 main/flow.c 调用) ---- */
void ui_port_set_page(ui_page_t page)
{
    /* 页面切换不能丢(调用方多是事件回调, 只发一次): 短暂等锁 */
    if (!s_ui_ready || lvgl_port_lock(pdMS_TO_TICKS(500))) {
        bool changed = (s_model.page != page);
        s_model.page = page;
        unlock_model();
        if (changed) ESP_LOGI(TAG, "page -> %d", (int)page);
    } else {
        ESP_LOGW(TAG, "page -> %d: lvgl lock timeout", (int)page);
    }
}

void ui_port_ui_ready(void)
{
    s_ui_ready = true;
    if (s_screen_off) screen_apply(true);      /* 屏幕还没起来时就请求过熄屏: 现在补上 */
}

/* ==================== 熄屏 / 亮屏 ====================
 * 熄屏 = 面板关显示(28h)+ 停 LVGL 的节拍: 不再刷屏, 触摸轮询也不再跑(tp_read_cb 还挡一道)。
 * 播放、网络、数据模型照常更新; 亮屏后整屏重画, 看到的就是最新的状态。
 * 面板命令与 LVGL 刷屏共用总线, 所以要拿 LVGL 锁(调用方在板级监测任务上, 与 LVGL 任务同优先级, 等得到) */

/* 调用方不持锁: 本函数自己拿锁。LVGL 没起来(无屏运行)时面板还没初始化, 返回错误 */
static esp_err_t screen_apply(bool off)
{
    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGW(TAG, "screen %s: lvgl lock timeout", off ? "off" : "on");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = drv_display_sleep(off);
    if (err == ESP_OK && s_ui_ready) {
        if (off) {
            lvgl_port_stop();                 /* 已停时返回 INVALID_STATE(排障命令 disp 也会停它), 无妨 */
        } else {
            esp_err_t rerr = lvgl_port_resume();
            if (rerr != ESP_OK && rerr != ESP_ERR_INVALID_STATE) err = rerr;
        }
    }
    lvgl_port_unlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "screen %s: %s", off ? "off" : "on", esp_err_to_name(err));
        return err;
    }
    if (!off) {
        /* 开显示后面板要一点时间才收像素: 等一下再整屏重画, 并让页面马上读一遍数据模型 */
        vTaskDelay(pdMS_TO_TICKS(SCREEN_ON_SETTLE_MS));
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            lv_obj_invalidate(lv_screen_active());
            app_ui_refresh();
            lvgl_port_unlock();
        }
    }
    ESP_LOGI(TAG, "screen %s", off ? "off" : "on");
    return ESP_OK;
}

void ui_port_set_screen_off(bool off)
{
    if (off == s_screen_off) return;
    s_screen_off = off;                       /* 先挡住触摸 */
    if (screen_apply(off) != ESP_OK) s_screen_off = !off;   /* 没做成: 状态退回去 */
}

bool ui_port_screen_off(void)
{
    return s_screen_off;
}

/* ================= 触摸(LVGL pointer indev; 轮询读数) ================= */
static esp_lcd_touch_handle_t s_tp;
static int16_t s_last_x, s_last_y;
static bool s_tp_down;
static volatile bool s_tp_log = true;      /* 按下/松开边沿日志(首板校准期常开, M4 关) */
static uint32_t s_tp_read_fail;            /* I2C 读失败累计 */

/* ---- 调试: 注入触摸(CLI `tap` / `drag`)。没有手指也能验证点击和滚动: 注入期间 tp_read_cb 不读
 * 触摸芯片, 按这里给的轨迹报点(dur_ms 内从 (x0, y0) 匀速移到 (x1, y1), 然后松开; 点一下就是
 * 起终点相同)。只许一拍注入: 上一个还没走完就拒绝 ---- */
static struct {
    volatile bool on;
    int64_t t0_us;
    int     dur_ms;
    int     x0, y0, x1, y1;
} s_inject;

esp_err_t ui_port_touch_inject(int x0, int y0, int x1, int y1, int dur_ms)
{
    if (s_tp == NULL) return ESP_ERR_INVALID_STATE;
    if (dur_ms < 50) dur_ms = 50;
    if (dur_ms > 5000) dur_ms = 5000;
    if (s_inject.on) return ESP_ERR_INVALID_STATE;
    s_inject.x0 = x0;
    s_inject.y0 = y0;
    s_inject.x1 = x1;
    s_inject.y1 = y1;
    s_inject.dur_ms = dur_ms;
    s_inject.t0_us = esp_timer_get_time();
    s_inject.on = true;                     /* tp_read_cb 在 LVGL 任务里读 */
    return ESP_OK;
}

/* 在 LVGL 任务上下文、持 LVGL 锁时被调用(esp_lvgl_port 的任务循环) */
static void tp_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    /* 熄屏: 不碰触摸芯片; 熄屏前按住的那一下也不许在亮屏后接着走。
     * 调试注入(tap / drag)同理丢掉: 否则亮屏后第一拍会把它当成一次点按 */
    if (s_screen_off) {
        s_inject.on = false;
        if (s_tp_down) {
            s_tp_down = false;
            app_ui_touch(false, s_last_x, s_last_y);
        }
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (s_inject.on) {
        int ms = (int)((esp_timer_get_time() - s_inject.t0_us) / 1000);
        if (ms >= s_inject.dur_ms) {
            s_inject.on = false;
            data->state = LV_INDEV_STATE_RELEASED;
            data->point.x = (int16_t)s_inject.x1;
            data->point.y = (int16_t)s_inject.y1;
            return;
        }
        data->point.x = (int16_t)(s_inject.x0 + (s_inject.x1 - s_inject.x0) * ms / s_inject.dur_ms);
        data->point.y = (int16_t)(s_inject.y0 + (s_inject.y1 - s_inject.y0) * ms / s_inject.dur_ms);
        data->state = LV_INDEV_STATE_PRESSED;
        return;
    }
    if (s_tp == NULL) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    /* ① 读芯片。失败时按"松开"处理 —— 不沿用上一次的触点(否则 I2C 一出错触点就卡住) */
    esp_err_t err = esp_lcd_touch_read_data(s_tp);
    if (err != ESP_OK) {
        s_tp_read_fail++;
        if (cube_log_every_n(s_tp_read_fail, 500)) {      /* 第 1 次和之后每 500 次 */
            ESP_LOGW(TAG, "touch read failed (%s, %u times)", esp_err_to_name(err),
                     (unsigned)s_tp_read_fail);
        }
        if (s_tp_down) {
            s_tp_down = false;
            app_ui_touch(false, s_last_x, s_last_y);
        }
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    /* 原始坐标(方向变换前), 只用于校准日志 */
    uint16_t raw_x = 0, raw_y = 0;
    portENTER_CRITICAL(&s_tp->data.lock);
    if (s_tp->data.points > 0) {
        raw_x = s_tp->data.coords[0].x;
        raw_y = s_tp->data.coords[0].y;
    }
    portEXIT_CRITICAL(&s_tp->data.lock);

    /* ② 变换后的屏幕坐标(esp_lcd_touch 按 BOARD_TP_* 做软件方向变换) */
    esp_lcd_touch_point_data_t pt[1];
    uint8_t n = 0;
    bool pressed = esp_lcd_touch_get_data(s_tp, pt, &n, 1) == ESP_OK && n > 0;
    if (pressed) {
        s_last_x = (int16_t)pt[0].x;
        s_last_y = (int16_t)pt[0].y;
    }
    if (pressed != s_tp_down) {
        s_tp_down = pressed;
        if (s_tp_log) {
            if (pressed) {
                ESP_LOGI(TAG, "TP down raw=(%u,%u) -> screen=(%d,%d)", (unsigned)raw_x,
                         (unsigned)raw_y, (int)s_last_x, (int)s_last_y);
            } else {
                /* 松开时芯片不报坐标(raw 无意义), 只打最后按住的位置 */
                ESP_LOGI(TAG, "TP up last=(%d,%d)", (int)s_last_x, (int)s_last_y);
            }
        }
        /* 边沿才喂页面层: 松开时用最后按住的坐标画留痕点 */
        app_ui_touch(pressed, s_last_x, s_last_y);
    } else if (pressed) {
        app_ui_touch(true, s_last_x, s_last_y);   /* 按住拖动: 每拍更新圆点 */
    }
    data->point.x = s_last_x;
    data->point.y = s_last_y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t ui_port_touch_start(void)
{
    /* 系统总线由 drv_board 持有(PMIC/RTC 同线) */
    esp_err_t err = drv_touch_start(drv_board_i2c_bus());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch degraded: %s", esp_err_to_name(err));
        return err;                          /* UI 无触摸仍完整(CLI 通道) */
    }
    s_tp = drv_touch_handle();
    if (!lvgl_port_lock(100)) return ESP_ERR_TIMEOUT;
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, tp_read_cb);
    lv_indev_set_display(in, lv_display_get_default());
    lv_indev_set_mode(in, LV_INDEV_MODE_TIMER);
    lv_timer_set_period(lv_indev_get_read_timer(in), 16);  /* ~60Hz 跟手 */
    lvgl_port_unlock();
    ESP_LOGI(TAG, "touch indev up");
    return ESP_OK;
}

/* ---- CLI 排障: 立即读一拍; 边沿日志开关 ---- */
esp_err_t ui_port_touch_sample(drv_touch_sample_t *out)
{
    return drv_touch_sample(out);
}

void ui_port_touch_log(bool on)
{
    s_tp_log = on;
}

bool ui_port_touch_log_enabled(void)
{
    return s_tp_log;
}

uint32_t ui_port_touch_fail_count(void)
{
    return s_tp_read_fail;
}

/* ---- ui_model.h 契约实现 ---- */
const ui_model_t *ui_model(void)
{
    return &s_model;
}

/* 调音量的唯一入口(按键 / 控制台 / 将来的音量条都走这里): 生效 + 记下来(延迟落盘)+ 让提示条弹出来。
 * hint = 这次要不要弹音量提示(熄屏时不弹) */
static void apply_volume(int percent, bool hint)
{
    percent = cube_clamp(percent, 0, 100);
    audio_mixer_set_master_volume(percent);
    app_settings_set_volume(percent);
    if (hint) s_model.volume_seq++;
}

void ui_ctl_set_volume(int percent)
{
    apply_volume(percent, true);
}

void ui_ctl_volume_step(int delta)
{
    apply_volume(audio_mixer_get_master_volume() + delta, !s_screen_off);
}

/* 亮度: 面板命令与 LVGL 刷屏共用 SPI 总线, 必须持 LVGL 锁(esp_lvgl_port 的锁是递归
 * 互斥量, 在 LVGL 任务自己的回调里再锁一次不死锁) */
void ui_ctl_set_brightness(int percent)
{
    percent = cube_clamp(percent, 0, 100);
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        esp_err_t err = drv_display_set_brightness(percent);
        lvgl_port_unlock();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "brightness: %s", esp_err_to_name(err));
            return;
        }
        s_model.brightness = percent;
        app_settings_set_brightness(percent);
    } else {
        ESP_LOGW(TAG, "brightness: lvgl lock timeout");
    }
}

/* 用户点了"刷新二维码"(LVGL 任务里被调): 转给登录态任务 */
void ui_ctl_login_refresh(void)
{
    app_session_refresh_qr();
}

/* ---- M3: 歌单 / 播放 ---- */

/* 页面在 LVGL 任务里按序号要一首歌(整首拷贝, 不留指针) */
bool ui_ctl_lib_row(int index, ui_lib_row_t *out)
{
    if (out == NULL || index < 0) return false;
    memset(out, 0, sizeof(*out));
    ncm_song_info_t s;
    if (!app_ncm_lib_song_copy((size_t)index, &s)) return false;
    out->valid = true;
    /* 播不了 = 服务器说了这个账号没权限(st / pl), 或者播放器试过取不到地址。没拿到可播性
     * 信息的先按能播显示, 以取地址的结果为准 */
    out->unplayable = s.priv_known && !s.playable;
    copy_str(out->name, sizeof(out->name), s.name);
    copy_str(out->artist, sizeof(out->artist), s.artist);
    out->duration_ms = s.duration_ms;
    return true;
}

void ui_ctl_play(int index)
{
    esp_err_t err = app_player_play(index);
    if (err != ESP_OK) ESP_LOGW(TAG, "play %d: %s", index, esp_err_to_name(err));
}

void ui_ctl_toggle(void)
{
    app_player_toggle();
}

void ui_ctl_next(void)
{
    app_player_next();
}
