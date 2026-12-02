/*
 * ui_port_model.c —— ui_model.h 的设备后端: 事件 → 界面数据模型(单写者)、每秒节拍(内部约定见 ui_port_internal.h)
 *
 * 搬自 esp-cube main/ui_port_esp.c(2026-11-28), 保留: 模型快照 + 事件总线订阅 + 音量/亮度控制。
 * 去掉电台/蓝牙/AI/表情/助理相关(DESIGN.md §7.1: "触摸接入 LVGL: 只抄这一段")。M1 新增: 配网窗口事件 →
 * 快照(热点名/密码/状态) + 生成配网页地址的二维码; 每秒采集 WiFi 链路信息(热点名/信号/IP);
 * 当前页面由 main/shell.c 决定并经本文件写入。
 *
 * 职责(契约见 app_ui/ui/ui_model.h):
 *   - 订阅事件总线 → 更新快照; int/bool/枚举字段按原子读写;
 *   - 【字符串与二维码指针】的写入与 LVGL 任务互斥: UI 起来之后必须持 LVGL 锁 —— 但事件
 *     回调所在的任务不能被渲染阻塞, 所以只用"拿不到就等下一次"的不等待锁;
 *   - 没有事件可依赖的状态(存储卡在不在、网络通没通、时间同步过没有、链路信息)在每秒节拍里轮询。
 *
 * 快照单写者: 界面后端这四个文件(模型里的字符串只有本文件写)。UI 任务只读轮询。
 */
#include "ui_port_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "cubecore.h"
#include "pod_events.h"
#include "audio_mixer.h"
#include "app_board.h"
#include "app_net.h"
#include "app_storage.h"
#include "app_prov_web.h"
#include "app_session.h"
#include "ncm_library.h"
#include "app_player.h"
#include "app_settings.h"

#include "ui_port_esp.h"

static const char *TAG = "uiport";

ui_model_t s_model;                         /* 全机唯一的界面数据模型(声明见 ui_port_internal.h) */

/* 配网页地址的二维码: 模块位图(1 位/模块), PSRAM 懒分配 */
static uint8_t *s_qr_bits;
static uint8_t s_qr_size;

void copy_str(char *dst, size_t cap, const char *src)
{
    (void)cube_utf8_copy(dst, cap, src);
}

/* ==================== 界面契约与事件词汇表的数值一致性 ====================
 * ui_model.h 里凡是注明"数值与事件总线上的 … 一致"的枚举, 都在这里断言(2026-11-29 架构重构批次 G 补全并集中:
 * 原来只断言了登录 / 歌单 / 播放器 / 提示四组, 配网与电池两组漏了)。只能放在装配层: 这里的文件同时看得见
 * ui_model.h(app_ui)和 pod_events.h, 而 app_ui 自己不许依赖事件词汇表。
 * 转成 int 比较: 不同枚举类型直接比较会被编译器警告 */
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
_Static_assert(UI_SAME(UI_PROV_STOPPED, CUBE_PROV_STOPPED) && UI_SAME(UI_PROV_WAIT_PHONE, CUBE_PROV_WAIT_PHONE) &&
               UI_SAME(UI_PROV_PHONE_CONNECTED, CUBE_PROV_PHONE_CONNECTED) &&
               UI_SAME(UI_PROV_CONNECTING, CUBE_PROV_CONNECTING) &&
               UI_SAME(UI_PROV_FAILED, CUBE_PROV_FAILED) && UI_SAME(UI_PROV_SUCCESS, CUBE_PROV_SUCCESS),
               "ui_prov_state_t 与 cube_prov_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_LIB_NONE, CUBE_LIB_NONE) && UI_SAME(UI_LIB_LOADING, CUBE_LIB_LOADING) &&
               UI_SAME(UI_LIB_READY, CUBE_LIB_READY) && UI_SAME(UI_LIB_EMPTY, CUBE_LIB_EMPTY) &&
               UI_SAME(UI_LIB_ERROR, CUBE_LIB_ERROR) &&
               UI_SAME(UI_LIB_UNAVAILABLE, CUBE_LIB_UNAVAILABLE),
               "ui_lib_state_t 与 cube_lib_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_PLAYER_IDLE, CUBE_PLAYER_IDLE) && UI_SAME(UI_PLAYER_LOADING, CUBE_PLAYER_LOADING) &&
               UI_SAME(UI_PLAYER_PLAYING, CUBE_PLAYER_PLAYING) && UI_SAME(UI_PLAYER_PAUSED, CUBE_PLAYER_PAUSED),
               "ui_player_state_t 与 cube_player_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_TOAST_NONE, CUBE_PLAYER_TOAST_NONE) && UI_SAME(UI_TOAST_SKIP, CUBE_PLAYER_TOAST_SKIP) &&
               UI_SAME(UI_TOAST_NET, CUBE_PLAYER_TOAST_NET) &&
               UI_SAME(UI_TOAST_ALL_SKIP, CUBE_PLAYER_TOAST_ALL_SKIP) &&
               UI_SAME(UI_TOAST_TRIAL, CUBE_PLAYER_TOAST_TRIAL),
               "ui_toast_t 与 cube_player_toast_t 的数值必须一致");
_Static_assert(UI_SAME(UI_LYRIC_IDLE, CUBE_LYRIC_IDLE) && UI_SAME(UI_LYRIC_LOADING, CUBE_LYRIC_LOADING) &&
               UI_SAME(UI_LYRIC_READY, CUBE_LYRIC_READY) && UI_SAME(UI_LYRIC_UNSYNCED, CUBE_LYRIC_UNSYNCED) &&
               UI_SAME(UI_LYRIC_NONE, CUBE_LYRIC_NONE),
               "ui_lyric_state_t 与 cube_lyric_state_t 的数值必须一致");
_Static_assert(UI_SAME(UI_BATT_DISCHARGING, CUBE_BATT_DISCHARGING) && UI_SAME(UI_BATT_CHARGING, CUBE_BATT_CHARGING) &&
               UI_SAME(UI_BATT_FULL, CUBE_BATT_FULL) && UI_SAME(UI_BATT_NOT_CHARGING, CUBE_BATT_NOT_CHARGING),
               "ui_batt_state_t 与 cube_batt_state_t 的数值必须一致");
#undef UI_SAME
/* (ui_net_state_t 与 ui_page_t 是模型自己的, 事件词汇表里没有对应的枚举, 后端从 WiFi 事件换算 / 自己决定) */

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
    if (!ui_model_lock(can_wait ? pdMS_TO_TICKS(200) : 0)) return;
    s_model.login.state = (ui_login_state_t)state;
    s_model.login.can_refresh = app_session_can_refresh();
    app_session_state_text(s_model.login.msg, sizeof(s_model.login.msg));
    copy_str(s_model.login.nick, sizeof(s_model.login.nick), app_session_nickname());
    s_model.login.uid = app_session_uid();
    s_model.login.qr = qr_on ? bits : NULL;
    s_model.login.qr_size = qrn;
    ui_model_unlock();
    s_login_dirty = false;
}

/* 歌单的标量和名字抄进模型(歌名不进模型: 页面按序号经 ui_ctl_lib_row 向歌单组件要)。
 * 本函数在 ncm 任务(发事件的那一个)或定时器任务里被调: 读 app_ncm 的只读接口 */
static void sync_library(bool can_wait)
{
    if (!ui_model_lock(can_wait ? pdMS_TO_TICKS(200) : 0)) return;
    for (int src = 0; src < UI_SRC_COUNT; src++) {
        ui_lib_t *lib = &s_model.libs[src];
        lib->state = (ui_lib_state_t)app_ncm_src_state((ncm_source_t)src);
        lib->count = (uint32_t)app_ncm_src_count((ncm_source_t)src);
        const ncm_playlist_t *pl = app_ncm_src_playlist((ncm_source_t)src);
        if (pl != NULL) lib->total = pl->track_count;
        copy_str(lib->name, sizeof(lib->name), pl != NULL ? pl->name : "");
    }
    ui_model_unlock();
    s_lib_dirty = false;
}

/* 播放器的标量抄进模型(便宜, 每次节拍都抄; 事件只负责把提示及时送到)。
 * "当前是哪一首"(歌 id / 歌名 / 歌手)里有字符串, 要持锁写, 所以换歌了才抄一次: 拿不到锁就留着, 下一拍再抄 ——
 * 那一拍里歌 id 还是上一首的, 页面不会看到"歌名换了、歌 id 没换"的半截状态 */
static uint64_t s_song_drawn;              /* 模型里的歌 id / 歌名 / 歌手对应哪一首(0 = 没在播) */
static bool     s_song_dirty = true;

/* ---- 歌词 ----
 * 模型里的歌词状态换了一份(哪一首、什么状态、几行)就把序号 +1: 页面看到序号变了才重新取 */
static void set_lyric(ui_lyric_state_t st, uint64_t song_id, uint16_t lines)
{
    ui_lyric_t *l = &s_model.lyric;
    if (l->state == st && l->song_id == song_id && l->line_count == lines) return;
    l->state = st;
    l->song_id = song_id;
    l->line_count = lines;
    l->version++;                               /* 最后写 */
}

static void sync_player(bool can_wait)
{
    s_model.player.state = app_player_state();
    s_model.player.index = app_player_index();
    s_model.player.pos_ms = app_player_position_ms();
    s_model.player.duration_ms = app_player_duration_ms();
    ncm_song_info_t s;
    uint64_t id = 0;
    const char *title = "";
    const char *artist = "";
    ncm_source_t src = app_player_source();
    int32_t idx = s_model.player.index;
    if (s_model.player.state != UI_PLAYER_IDLE && idx >= 0 &&
        app_ncm_src_song_copy(src, (size_t)idx, &s)) {
        id = s.id;
        title = s.name;
        artist = s.artist;
    }
    if (id == s_song_drawn && !s_song_dirty) return;
    /* 这一首的歌词先问歌单服务"结论有了没有": 有就直接写进模型(比如退回上一首时缓存里还是它);
     * 没有就先把模型置成"正在取", 解锁之后请它去取 —— 结论会经 CUBE_EVT_LYRIC 回来 */
    bool cached = false;
    ncm_lyric_info_t info = {0};
    if (id != 0) {
        app_ncm_lyric_info(&info);
        cached = (info.song_id == id);
    }
    if (!ui_model_lock(can_wait ? pdMS_TO_TICKS(200) : 0)) return;
    s_model.player.source = (ui_source_t)src;
    s_model.player.song_id = id;
    copy_str(s_model.player.title, sizeof(s_model.player.title), title);
    copy_str(s_model.player.artist, sizeof(s_model.player.artist), artist);
    /* 歌词的状态与"当前是哪一首"在同一把锁里一起写: 页面不会看到"歌换了、歌词还是上一首的" */
    if (id == 0) {
        set_lyric(UI_LYRIC_IDLE, 0, 0);                     /* 没在播 = 没有歌词可说 */
    } else if (cached) {
        set_lyric((ui_lyric_state_t)info.state, id, info.line_count);
    } else {
        set_lyric(UI_LYRIC_LOADING, 0, 0);                  /* 歌 id 先留 0: 结论回来之前页面不会拿它去找歌词 */
    }
    ui_model_unlock();
    s_song_drawn = id;
    s_song_dirty = false;
    if (id != 0 && !cached) (void)app_ncm_request_lyric(id);
}

/* 歌单服务给出了某一首的结论。只认"就是现在这首"的; 属于上一首的不理(下一拍会重新问) */
static void on_lyric_evt(const cube_lyric_evt_t *e)
{
    if (e->song_id != s_song_drawn) return;
    set_lyric((ui_lyric_state_t)e->state, e->song_id, e->line_count);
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
        if (data != NULL && len == sizeof(int)) s_model.sys.volume = *(const int *)data;
        break;
    case CUBE_EVT_BATTERY:
        if (data != NULL && len == sizeof(cube_battery_t)) {
            const cube_battery_t *b = (const cube_battery_t *)data;
            s_model.sys.battery_pct = b->percent;
            s_model.sys.battery_state = b->state;
        }
        break;
    case CUBE_EVT_WIFI_CONNECTED:
        s_model.net.state = UI_NET_UP;
        break;
    case CUBE_EVT_WIFI_DISCONNECTED:
        /* 开/关热点也会产生一次断开通知: 已有凭据的设备此时是"正在重连" */
        if (s_model.net.state != UI_NET_OFF) s_model.net.state = UI_NET_CONNECTING;
        break;
    case CUBE_EVT_SD_READY:
        s_model.sys.sd_ok = true;
        break;
    case CUBE_EVT_PROV: {
        const cube_prov_evt_t *e = (const cube_prov_evt_t *)data;
        if (data == NULL || len != sizeof(*e)) break;
        if (e->state == CUBE_PROV_STOPPED) {
            if (ui_model_lock(0)) {
                s_model.prov.state = UI_PROV_STOPPED;
                s_model.prov.msg[0] = 0;
                s_model.prov.qr = NULL;
                ui_model_unlock();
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
        if (ui_model_lock(0)) {
            s_model.prov.state = (ui_prov_state_t)e->state;
            copy_str(s_model.prov.ssid, sizeof(s_model.prov.ssid), ssid);
            copy_str(s_model.prov.pass, sizeof(s_model.prov.pass), pass);
            copy_str(s_model.prov.msg, sizeof(s_model.prov.msg), e->msg);
            s_model.prov.qr = s_qr_bits;
            s_model.prov.qr_size = s_qr_size;
            ui_model_unlock();
        }
        break;
    }
    case CUBE_EVT_LOGIN:
        if (data == NULL || len != sizeof(cube_login_evt_t)) break;
        sync_login(true);
        break;
    case CUBE_EVT_LIBRARY:
        /* 歌单的总数只在事件里带着(载入中就知道一共多少首); 事件里说是哪个源就更新哪个 */
        if (data == NULL || len != sizeof(cube_library_evt_t)) break;
        sync_library(true);
        break;
    case CUBE_EVT_LYRIC:
        if (data == NULL || len != sizeof(cube_lyric_evt_t)) break;
        on_lyric_evt((const cube_lyric_evt_t *)data);
        break;
    case CUBE_EVT_PLAYER:
        if (data == NULL || len != sizeof(cube_player_evt_t)) break;
        sync_player(true);
        if (((const cube_player_evt_t *)data)->toast != CUBE_PLAYER_TOAST_NONE) {
            s_model.hint.toast = (ui_toast_t)((const cube_player_evt_t *)data)->toast;
            s_model.hint.toast_seq++;             /* 页面看到序号变了就重新显示 2 秒 */
        }
        break;
    default:
        break;
    }
}

/* 日期(主页"每日推荐"卡片用): 时间可信才给月 / 日, 否则为 0。
 * 设备对时(SNTP)得到的是 UTC, 固件里没有设时区, 这里按东八区换算 —— 用户在中国、每日推荐也按北京时间算日;
 * 这是主开发 Agent 的默认取值, 可改 */
#define UI_DATE_TZ_OFFSET_SEC (8 * 3600)

static void sys_sync_date(bool time_synced)
{
    s_model.sys.month = 0;
    s_model.sys.day = 0;
    if (!time_synced) return;
    time_t local = time(NULL) + UI_DATE_TZ_OFFSET_SEC;
    struct tm tm;
    if (gmtime_r(&local, &tm) != NULL) {
        s_model.sys.month = (uint8_t)(tm.tm_mon + 1);
        s_model.sys.day = (uint8_t)tm.tm_mday;
    }
}

/* ---- 1s 节拍(esp_timer 任务上下文): 轮询没有事件可依赖的状态 ---- */
static void port_tick_cb(void *arg)
{
    (void)arg;
    s_model.sys.sd_ok = app_storage_ok();
    if (s_model.net.state != UI_NET_OFF && !app_net_is_up()) {
        s_model.net.state = UI_NET_CONNECTING;
    }
    s_model.sys.time_synced = app_board_time_synced();
    sys_sync_date(s_model.sys.time_synced);

    /* 登录 / 歌单快照: 上次没抄成(等不到锁)的在这里补 */
    if (s_login_dirty) sync_login(false);
    if (s_lib_dirty) sync_library(false);
    sync_player(false);

    /* WiFi 链路信息: 只在联网状态页用得到才读(WiFi 驱动的查询放在定时器任务里, 越少越好) */
    if (s_model.net.state != UI_NET_OFF) {
        app_net_link_t link;
        (void)app_net_link_info(&link);
        if (ui_model_lock(0)) {
            copy_str(s_model.net.ssid, sizeof(s_model.net.ssid), link.ssid);
            s_model.net.rssi = link.rssi;
            copy_str(s_model.net.ip, sizeof(s_model.net.ip), link.ip);
            ui_model_unlock();
        }
    }
}

static void port_pos_tick_cb(void *arg)
{
    (void)arg;
    s_model.player.pos_ms = app_player_position_ms();     /* 只读播放器的快照, 便宜 */
}

/* ---- 初始化(main 在 app_ui_start 之前调用) ---- */
esp_err_t ui_port_init(void)
{
    memset(&s_model, 0, sizeof(s_model));
    s_model.sys.volume = audio_mixer_get_master_volume();
    s_model.sys.brightness = app_settings_brightness();
    s_model.sys.battery_pct = 0xFF;
    s_model.net.state = app_net_has_credentials() ? UI_NET_CONNECTING : UI_NET_OFF;
    s_model.page = UI_PAGE_NET;
    s_model.net.rssi = 127;
    s_model.player.index = -1;                           /* 没在播 */
    /* 歌单: 登录之后由歌单组件的事件更新(三个源都会自动载入) */
    s_model.libs[UI_SRC_DAILY].state = UI_LIB_NONE;
    s_model.libs[UI_SRC_HOT].state = UI_LIB_NONE;
    s_model.libs[UI_SRC_LIKED].state = UI_LIB_NONE;
    s_model.lyric.state = UI_LYRIC_IDLE;

    cube_battery_t b;
    if (app_board_battery(&b)) {
        s_model.sys.battery_pct = b.percent;
        s_model.sys.battery_state = b.state;
    }
    s_model.sys.sd_ok = app_storage_ok();
    s_model.sys.time_synced = app_board_time_synced();
    sys_sync_date(s_model.sys.time_synced);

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
    /* 进度每 200ms 刷一次(滚动歌词要跟着进度走; 其余的状态照旧 1 秒一次 —— 查 WiFi 链路那些不便宜) */
    esp_timer_handle_t pos_tick;
    const esp_timer_create_args_t pa = {
        .name = "uiport_pos", .callback = port_pos_tick_cb,
    };
    err = esp_timer_create(&pa, &pos_tick);
    if (err == ESP_OK) err = esp_timer_start_periodic(pos_tick, 200000);
    if (err != ESP_OK) ESP_LOGW(TAG, "pos timer: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "ui_port ready (vol=%d net=%d)", s_model.sys.volume, (int)s_model.net.state);
    return err;
}

/* ---- 页面切换(装配层 main/shell.c 调用) ---- */
void ui_port_set_page(ui_page_t page)
{
    /* 页面切换不能丢(调用方多是事件回调, 只发一次): 短暂等锁 */
    if (ui_model_lock(pdMS_TO_TICKS(500))) {
        bool changed = (s_model.page != page);
        s_model.page = page;
        ui_model_unlock();
        if (changed) ESP_LOGI(TAG, "page -> %d", (int)page);
    } else {
        ESP_LOGW(TAG, "page -> %d: lvgl lock timeout", (int)page);
    }
}

/* ---- ui_model.h 契约实现 ---- */
const ui_model_t *ui_model(void)
{
    return &s_model;
}
