/*
 * prov_web.c —— 网页配网: 热点上的 HTTP 服务 + 配网窗口的生命周期(说明见 app_prov_web.h)
 *
 * 任务与上下文:
 *   httpd 任务(内部栈 8KB): 处理请求。扫描、试连结果的等待、成功后的凭据持久化(flash 写)
 *     都在这里 —— 栈在内部 RAM 是"写 NVS 的任务栈不能放 PSRAM"的要求。
 *   prov 任务(内部栈, 窗口期存活): 每 250ms 给判定逻辑计时(试连超时)、窗口空闲超时、
 *     在状态变化时发 CUBE_EVT_PROV(派发在本任务栈上, 不占事件任务那 2.3KB 的小栈)、
 *     执行关窗序列(关服务 + 关热点; 关服务要等 httpd 任务退出, 不能在 httpd 任务里做)。
 *   WiFi/网络事件回调(事件任务): 只取锁、改判定逻辑、置脏标志。
 *
 * 热点在试连时会跟着 STA 换无线信道, 手机那条 POST 请求经常半路断掉 —— 网页端对"断掉"
 * 不当失败处理, 改为轮询 /api/status; 设备屏幕是权威结果(prov_page.c 的说明)。
 */
#include "app_prov_web.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sdkconfig.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "lwip/sockets.h"       /* struct ifreq(服务只绑定热点接口) */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cube_tasks.h"
#include "cubecore.h"
#include "pod_events.h"
#include "app_net.h"
#include "prov_logic.h"
#include "prov_page.h"          /* 网页的 HTML 由 prov_http.c 发 */
#include "prov_http.h"

static const char *TAG = "prov";

#define PROV_URL          "http://192.168.4.1"
#define PROV_SSID_PREFIX  "esp-pod-"
#define PROV_AP_MAX       32          /* 列表最多列多少个热点 */
#define PROV_BODY_MAX     384         /* POST 请求体上限(密码最长 64, 名字最长 32×多字节) */
#define PROV_TICK_MS      250

static SemaphoreHandle_t s_lock;         /* 保护 s_logic / s_idle_ms(短临界) */
static prov_logic_t s_logic;
static uint32_t s_idle_ms;
static volatile bool s_stop_req;         /* 有任务请求关窗(httpd 任务在试连成功后) */
static volatile bool s_active;
static bool s_idle_timeout_en;
static TaskHandle_t s_task;
static bool s_evt_hooked;                  /* 已挂上总线订阅 + WiFi 事件: do_stop() 负责注销 */
static char s_ap_ssid[33];
static char s_ap_pass[64];
static prov_state_t s_published;         /* 上次发给屏幕的状态 */

/* ==================== 热点加密方式 ==================== */

static void on_net_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_active) return;
    bool changed = false;
    if (id == CUBE_EVT_WIFI_CONNECTED) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
            changed = prov_logic_result_ip(&s_logic);
            xSemaphoreGive(s_lock);
        }
    } else if (id == CUBE_EVT_WIFI_DISCONNECTED && data != NULL && len == sizeof(int)) {
        int reason = *(const int *)data;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
            changed = prov_logic_result_disconnected(&s_logic, reason);
            xSemaphoreGive(s_lock);
        }
    }
    if (changed && s_task != NULL) xTaskNotifyGive(s_task);
}

/* 有手机连上/离开热点(事件任务上下文: 只取锁改计数) */
static void on_wifi_ap_evt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (!s_active) return;
    if (id != WIFI_EVENT_AP_STACONNECTED && id != WIFI_EVENT_AP_STADISCONNECTED) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        prov_logic_phone(&s_logic, id == WIFI_EVENT_AP_STACONNECTED);
        xSemaphoreGive(s_lock);
    }
    if (s_task != NULL) xTaskNotifyGive(s_task);
}

/* ==================== 关窗(只在 prov 任务里执行; 之后的重启或删任务由调用处决定) ==================== */
static void do_stop(void)
{
    bool success;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        success = (s_logic.state == PROV_ST_SUCCESS);
        prov_logic_close(&s_logic);
        xSemaphoreGive(s_lock);
    } else {
        success = false;
    }
    s_active = false;                     /* 先摘牌: 事件回调不再进来 */
    if (s_evt_hooked) {
        cube_event_unsubscribe(on_net_evt);
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_wifi_ap_evt);
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_wifi_ap_evt);
        s_evt_hooked = false;
    }
    prov_http_stop();                    /* 等内置网页服务的任务退出 */
    esp_err_t nerr = app_net_ap_disable();   /* 回 STA 模式; 试连没提交的话把已保存的凭据换回去 */
    ESP_LOGI(TAG, "window closed: %s, soft-AP off (%s)", success ? "connected" : "not connected",
             esp_err_to_name(nerr));

    cube_prov_evt_t evt = { .state = CUBE_PROV_STOPPED };
    cube_event_publish(CUBE_EVT_PROV, &evt, sizeof(evt));
    s_task = NULL;
}

/* ==================== prov 任务 ==================== */
static void prov_task(void *arg)
{
    (void)arg;
    int64_t last_us = esp_timer_get_time();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PROV_TICK_MS));
        int64_t now_us = esp_timer_get_time();
        uint32_t dt_ms = (uint32_t)((now_us - last_us) / 1000);
        last_us = now_us;
        {
            /* 栈水位留证(每 60 秒): 核对 6KB 是否够(事件派发也在本栈上) */
            static uint32_t hwm_ms;
            hwm_ms += dt_ms;
            if (hwm_ms >= 60000) {
                hwm_ms = 0;
                ESP_LOGI(TAG, "prov task stack high-water %u bytes",
                         (unsigned)uxTaskGetStackHighWaterMark(NULL));
            }
        }

        bool publish = false;
        bool stop = false;
        bool abort_try = false;
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            abort_try = prov_logic_tick(&s_logic, dt_ms, CONFIG_ESP_POD_PROV_CONNECT_TIMEOUT_MS);
            if (s_stop_req) {
                s_stop_req = false;
                stop = true;
            } else if (s_idle_timeout_en && s_logic.state != PROV_ST_CONNECTING &&
                       s_logic.state != PROV_ST_SUCCESS) {
                s_idle_ms += dt_ms;
                if (s_idle_ms >= CONFIG_ESP_POD_PROV_WINDOW_TIMEOUT_MS) {
                    ESP_LOGW(TAG, "no activity for %u s, closing window", (unsigned)(s_idle_ms / 1000));
                    stop = true;
                }
            }
            if (s_logic.state != s_published) {
                s_published = s_logic.state;
                publish = true;
            }
            xSemaphoreGive(s_lock);
        }

        if (abort_try) {
            /* 超时判了失败: 驱动其实还停在"连接中", 让它停下, 否则下一次试连发不出去 */
            app_net_abort_try();
        }
        if (publish) {
            cube_prov_evt_t evt = { 0 };
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                evt.state = (uint8_t)s_logic.state;
                if (s_logic.state == PROV_ST_FAILED) {
                    prov_fail_text(s_logic.fail_reason, s_logic.fail_timeout, evt.msg, sizeof(evt.msg));
                } else {
                    snprintf(evt.msg, sizeof(evt.msg), "%s", prov_state_text(s_logic.state));
                }
                xSemaphoreGive(s_lock);
            }
            cube_event_publish(CUBE_EVT_PROV, &evt, sizeof(evt));
        }
        if (stop) {
            do_stop();
            vTaskDelete(NULL);    /* 窗口已关: 本任务结束 */
        }
    }
}

/* 内置网页服务在 prov_http.c(2026-11-29 架构重构: 原来这一节在这里) */

/* ==================== 对外 ==================== */
const char *app_prov_web_url(void)
{
    return PROV_URL;
}

const char *app_prov_web_state_word(void)
{
    prov_state_t st = PROV_ST_STOPPED;
    if (s_active && xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        st = s_logic.state;
        xSemaphoreGive(s_lock);
    }
    return prov_state_word(st);
}

bool app_prov_web_active(void)
{
    return s_active;
}

bool app_prov_web_ap_info(app_prov_web_ap_t *out)
{
    if (out == NULL || !s_active) return false;
    snprintf(out->ssid, sizeof(out->ssid), "%s", s_ap_ssid);
    snprintf(out->password, sizeof(out->password), "%s", s_ap_pass);
    return true;
}

esp_err_t app_prov_web_stop(void)
{
    if (!s_active) return ESP_ERR_INVALID_STATE;
    s_stop_req = true;
    if (s_task != NULL) xTaskNotifyGive(s_task);
    return ESP_OK;
}

esp_err_t app_prov_web_start(bool idle_timeout)
{
    if (s_active) return ESP_OK;
    ESP_RETURN_ON_FALSE(app_net_ready(), ESP_ERR_INVALID_STATE, TAG, "app_net not started");

    /* 热点名取 MAC 尾两字节(DESIGN.md §5.1: esp-pod-XXXX); 密码 8 位随机数字(WPA2 最短 8 位) */
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), PROV_SSID_PREFIX "%02X%02X", mac[4], mac[5]);
    snprintf(s_ap_pass, sizeof(s_ap_pass), "%08u", (unsigned)(esp_random() % 100000000u));

    if (s_lock == NULL) s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "lock");

    esp_err_t err = app_net_ap_enable(s_ap_ssid, s_ap_pass, 3);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap enable: %s", esp_err_to_name(err));
        (void)app_net_ap_disable();     /* 半途失败: 模式可能已切, 拉回 STA 并恢复自动重连 */
        return err;
    }

    /* 内置网页服务: 只在热点接口上监听。失败时服务没起(内部已经收拾干净), 这里负责关热点 */
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    esp_netif_t *ap_if = app_net_ap_netif();
    if (ap_if != NULL && esp_netif_get_netif_impl_name(ap_if, ifr.ifr_name) == ESP_OK) {
        err = prov_http_start(&(prov_http_host_t){ .lock = s_lock, .logic = &s_logic, .idle_ms = &s_idle_ms,
                                                   .stop_req = &s_stop_req, .task = &s_task }, &ifr);
    } else {
        err = prov_http_start(&(prov_http_host_t){ .lock = s_lock, .logic = &s_logic, .idle_ms = &s_idle_ms,
                                                   .stop_req = &s_stop_req, .task = &s_task }, NULL);
    }
    if (err != ESP_OK) {
        (void)app_net_ap_disable();
        return err;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        prov_logic_open(&s_logic);
        s_idle_ms = 0;
        s_published = PROV_ST_STOPPED;                /* 强制首发一条状态 */
        xSemaphoreGive(s_lock);
    }
    s_idle_timeout_en = idle_timeout;
    s_stop_req = false;
    s_active = true;

    err = cube_event_subscribe(on_net_evt, NULL);
    if (err == ESP_OK) {
        /* 从这一刻起 do_stop() 负责注销(下面两个 WiFi 事件处理器一起)。
         * 2026-11-28 上板抓到的 bug: 这行原来漏了 → 关窗时订阅不释放, 而事件总线不去重、
         * 订阅表只有 8 个槽 —— 第 6 次开窗起 subscribe 报 ESP_ERR_NO_MEM, 窗口再也开不了 */
        s_evt_hooked = true;
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_wifi_ap_evt, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_wifi_ap_evt, NULL);
    }
    if (err == ESP_OK) {
        /* 栈在内部 RAM(默认): 关窗序列里有 WiFi 模式切换; 窗口期存活, 关窗即删 */
        if (xTaskCreate(prov_task, CUBE_TASK_PROV_NAME, CUBE_TASK_PROV_STACK, NULL,
                        CUBE_TASK_PROV_PRIO, &s_task) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
        do_stop();               /* 任务没建成: s_task 仍是 NULL */
        return err;
    }
    ESP_LOGI(TAG, "window open: ap=\"%s\" %s  url=%s%s (caller stack high-water %u bytes)", s_ap_ssid,
             esp_netif_get_netif_impl_name(app_net_ap_netif(), ifr.ifr_name) == ESP_OK ? ifr.ifr_name : "?",
             PROV_URL, idle_timeout ? "" : " (stays open until provisioned)",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return ESP_OK;
}
