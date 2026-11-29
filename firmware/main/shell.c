/*
 * shell.c —— 应用控制器(规则见 shell.h)
 *
 * "开机连不上"的判定放在 esp_timer 的一次性定时器里: 到点还没拿到 IP 就开配网窗口。
 * 开窗的那一下会阻塞几百毫秒(停 WiFi → 切模式 → 起热点 → 起 HTTP 服务), 跑在定时器
 * 任务(栈约 3.6KB)里 —— app_prov_web_start() 结束时会打印调用者的栈高水位, 上板核对。
 *
 * 按键事件在板级监测任务的栈上同步派发(20ms 节拍、内部 RAM 4KB): 这里只做"转给入口"和打日志。
 * 熄屏 / 亮屏要发面板命令并拿 LVGL 锁(ui_port_set_screen_off), 音量走 ui_ctl_volume_step。
 * 调音量的步进只有一个定义(KEY_VOL_STEP), 两边一对正负。
 *
 * 两类决定各订阅过一次事件(合并前是 flow.c 与 keys.c 各一个订阅); 它们处理的事件互不重叠, 合成一个回调。
 */
#include "shell.h"

#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "cubecore.h"
#include "pod_events.h"
#include "app_net.h"
#include "app_prov_web.h"
#include "app_session.h"
#include "app_settings.h"
#include "ui_port_esp.h"

/* 日志标签沿用拆分前的两个: 排障时按标签筛的笔记与验证脚本(keys_check.py)认的是它们 */
static const char *TAG_FLOW = "flow";
static const char *TAG_KEYS = "keys";

#define KEY_VOL_STEP 5

static esp_timer_handle_t s_boot_timer;
static bool s_prov_window;      /* 配网窗口开着(或已请求开) */
static bool s_page_override;    /* CLI 强制了页面, 自动流程不再改 */

/* ==================== 显示哪一页 ==================== */

/* 自动流程下该显示哪一页: 配网窗口 > 联网中/没网 > 没登录登录页 > 登录了主页 */
static ui_page_t pick_page(void)
{
    if (s_prov_window) return UI_PAGE_PROV;
    if (!app_net_is_up()) return UI_PAGE_NET;
    return app_session_logged_in() ? UI_PAGE_HOME : UI_PAGE_LOGIN;
}

static void set_auto_page(void)
{
    if (!s_page_override) ui_port_set_page(pick_page());
}

static void open_prov(bool idle_timeout)
{
    if (s_prov_window) return;
    esp_err_t err = app_prov_web_start(idle_timeout);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_FLOW, "provisioning window failed: %s", esp_err_to_name(err));
        return;
    }
    s_prov_window = true;
    set_auto_page();
}

/* 开机后这么久还没拿到 IP(而 NVS 里有凭据): 多半换了路由器或密码, 让用户有机会重新配 */
static void boot_timeout_cb(void *arg)
{
    (void)arg;
    if (app_net_is_up() || s_prov_window) return;
    ESP_LOGW(TAG_FLOW, "no IP %d s after boot with saved credentials: opening provisioning window",
             CONFIG_ESP_POD_NET_BOOT_TIMEOUT_MS / 1000);
    open_prov(true);
    if (!s_prov_window) {
        /* 窗口没开成(WiFi 忙等): 5 分钟后再试, 期间照常自动重连 */
        esp_timer_start_once(s_boot_timer, (uint64_t)300 * 1000 * 1000);
    }
}

/* ==================== 事件 → 决定 ==================== */
static void shell_evt_cb(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    switch (id) {
    case CUBE_EVT_KEY: {
        const cube_key_evt_t *e = (const cube_key_evt_t *)data;
        if (data == NULL || len != sizeof(*e)) break;
        const bool power = (e->key == CUBE_KEY_POWER);
        if (e->act == CUBE_KEY_LONG_PRESS) {
            if (power) {
                /* 按住 1.5 秒时芯片通知; 再按住到 4 秒断电, 拦不住 —— 把没写的设置写下去 */
                ESP_LOGI(TAG_KEYS, "power key held: saving settings before power-off%s",
                         app_settings_dirty() ? "" : " (nothing to save)");
                app_settings_save_now();
            } else {
                bool off = !ui_port_screen_off();
                ESP_LOGI(TAG_KEYS, "bottom key long-press: screen %s", off ? "off" : "on");
                ui_port_set_screen_off(off);
            }
            break;
        }
        ui_ctl_volume_step(power ? +KEY_VOL_STEP : -KEY_VOL_STEP);
        break;
    }
    case CUBE_EVT_PROV: {
        const cube_prov_evt_t *e = (const cube_prov_evt_t *)data;
        if (data == NULL || len != sizeof(*e)) break;
        s_prov_window = (e->state != CUBE_PROV_STOPPED);
        set_auto_page();
        break;
    }
    case CUBE_EVT_WIFI_CONNECTED:
        (void)esp_timer_stop(s_boot_timer);      /* 连上了: 不用再开窗 */
        set_auto_page();
        break;
    case CUBE_EVT_WIFI_DISCONNECTED:
        set_auto_page();                         /* 回到联网状态页 */
        break;
    case CUBE_EVT_LOGIN:
        /* 登录状态变了: 重新挑一次页(登录了进主页, 退出登录回登录页) */
        set_auto_page();
        break;
    default:
        break;
    }
}

esp_err_t shell_start(void)
{
    ESP_RETURN_ON_ERROR(cube_event_subscribe(shell_evt_cb, NULL), TAG_FLOW, "subscribe");

    const esp_timer_create_args_t ta = {
        .callback = boot_timeout_cb,
        .name = "net_boot_to",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&ta, &s_boot_timer), TAG_FLOW, "timer");

    if (!app_net_has_credentials()) {
        /* 首次配网: 没有退路, 窗口一直开到配成功(阻塞几百毫秒, 在主任务里做) */
        open_prov(false);
    } else {
        set_auto_page();
        if (!app_net_is_up()) {
            esp_timer_start_once(s_boot_timer, (uint64_t)CONFIG_ESP_POD_NET_BOOT_TIMEOUT_MS * 1000);
        }
    }
    return ESP_OK;
}

bool shell_prov_window(void)
{
    return s_prov_window;
}

/* ==================== 控制台调试入口 ==================== */
esp_err_t shell_debug_page(const char *name)
{
    if (name == NULL) return ESP_ERR_INVALID_ARG;
    if (strcmp(name, "auto") == 0) {
        s_page_override = false;
        set_auto_page();
        return ESP_OK;
    }
    ui_page_t page;
    if (strcmp(name, "touch") == 0)      page = UI_PAGE_TOUCH_TEST;
    else if (strcmp(name, "prov") == 0)   page = UI_PAGE_PROV;
    else if (strcmp(name, "net") == 0)    page = UI_PAGE_NET;
    else if (strcmp(name, "login") == 0)  page = UI_PAGE_LOGIN;
    else if (strcmp(name, "home") == 0)   page = UI_PAGE_HOME;
    else return ESP_ERR_INVALID_ARG;
    s_page_override = true;
    ui_port_set_page(page);
    return ESP_OK;
}
