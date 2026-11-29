/*
 * app_net.c —— WiFi 管理实现(说明见 app_net.h)
 *
 * 重连策略(沿袭 esp-cube 的工程规范): 事件处理器【不得阻塞】——它运行在默认事件循环
 * 任务上(本板栈只有 2304B), 阻塞会卡死所有 WIFI/IP 事件分发(esp-cube 实测旧实现
 * vTaskDelay 最长 32s)。断线后改为 esp_timer 单次定时回调里发起 esp_wifi_connect,
 * 指数退避。
 *
 * 配网窗口的射频状态机(M1 新增; 生命周期参考 esp-cube app_prov.c 的 restore_sta):
 *   开窗  prov_guard(on) → esp_wifi_stop → 建 AP netif → APSTA 模式 → 配热点 → start
 *   试连  set_config(STA) → connect            (只改驱动的内存配置)
 *   提交  get_config → 自己写进 NVS(写完读回核对)  (只在连上之后)
 *   关窗  esp_wifi_stop → STA 模式 → (试连没提交: 把已保存的凭据换回驱动) → prov_guard(off)
 *         → start → STA_START 事件自动连接
 * 窗口期 STA 不自动重连, 所以一次试连只出一个结果(CONNECTED 或带原因码的 DISCONNECTED)。
 *
 * WiFi 凭据的存储(2026-11-28 更正): 存在我们自己的 NVS 键里(命名空间 "esp-pod", 键 "wifi_sta"),
 * 开机时读出来交给驱动; 驱动的配置存储全程是 WIFI_STORAGE_RAM。
 * M1 原先的做法是"提交时临时把驱动切到 WIFI_STORAGE_FLASH 再 set_config" —— 用户第一次用手机
 * 配网后一切正常, 但重启后凭据没了: 把板上的 NVS 分区读出来核对, 驱动那个命名空间里根本没有
 * STA 配置(已擦除条目数也是 0), 也就是那次调用返回了成功却没落盘。原因在闭源驱动里查不到,
 * 不再依赖它: 自己写、写完读回核对, 写没写上以读回为准。热点密码每次随机, 从来不存。
 */
#include "app_net.h"
#include "app_net_internal.h"

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <esp_check.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <sys/time.h>
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cubecore.h"
#include "pod_events.h"

static const char *TAG = "net";

#define SNTP_SERVER "ntp.aliyun.com"  /* 国内可靠(esp-cube 口径); LWIP_SNTP_MAX_SERVERS=1 */

/* ==================== 状态(三块共用, 见 app_net_internal.h) ==================== */
esp_timer_handle_t s_reconnect_timer;
volatile int s_retry_count = 0;
volatile bool s_got_ip;         /* STA 已获 IP */
volatile bool s_inited;
volatile bool s_have_creds;     /* 有一组已保存的凭据(= NVS 里有, 且已交给驱动) */
volatile bool s_prov_window;    /* 配网窗口期, 抑制自动重连 */
esp_netif_t *s_sta_netif;       /* STA 接口 */
esp_netif_t *s_ap_netif;        /* 热点接口(建一次, 常驻) */
volatile bool s_ap_on;
volatile bool s_trying;         /* 一次试连进行中(发起到提交/失败) */
volatile bool s_try_pending;    /* 自开机起发起过还没提交的试连: 驱动内存里的配置不是已保存的那份 */

/* 栈上出现过密码的副本用完即清: cube_wipe(cubecore) */
/* WiFi 凭据的持久化在 app_net_creds.c(2026-11-29 架构重构: 原来这一节在这里) */

/* esp_timer 回调上下文(定时器任务): 只做一次非阻塞 API 调用 */
static void wifi_reconnect_cb(void *arg)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "reconnect failed: %s", esp_err_to_name(err));
    }
}

/* SNTP 同步回调(lwIP 定时器线程: 只发一个事件, 订阅者回调须短小不阻塞)。
 * RTC 回写由 app_board 订阅本事件后在自己的任务里做 */
static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "time synced (sntp)");
    cube_event_publish(CUBE_EVT_TIME_SYNCED, NULL, 0);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            /* 起网统一在这里发起连接, 并撤掉在途的重连定时器: 关窗时"停网"产生的断开
             * 通知可能晚到, 与这里的首次连接重复 */
            (void)esp_timer_stop(s_reconnect_timer);
            if (s_have_creds && !s_prov_window) {
                esp_wifi_connect();         /* 事件驱动首次连接(配网窗口期不抢连) */
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *e = (const wifi_event_sta_disconnected_t *)data;
            int reason = (e != NULL) ? (int)e->reason : 0;
            if (!s_have_creds && !s_trying) {
                break;                      /* 本来就没在连(例如配网试连之外的掉线通知) */
            }
            if (s_trying) {
                /* 试连失败: 结果经下面的事件交给配网模块; 标志清掉, 允许下一次试连。
                 * 驱动内存里现在是这组没连上的凭据, 所以 s_try_pending 保持为真 */
                s_trying = false;
            }
            int shift = s_retry_count > WIFI_RETRY_MAX_SHIFT ? WIFI_RETRY_MAX_SHIFT
                                                             : s_retry_count;
            int delay_ms = WIFI_RETRY_MS_BASE << shift;
            s_retry_count++;
            s_got_ip = false;
            ESP_LOGW(TAG, "disconnected (reason=%d), retry in %dms(#%d)", reason, delay_ms,
                     s_retry_count);
            cube_event_publish(CUBE_EVT_WIFI_DISCONNECTED, &reason, sizeof(reason));
            if (s_prov_window) {
                break;              /* 配网窗口期: 不排重连 */
            }
            /* 指数退避后重连(定时器回调, 不阻塞事件循环) */
            (void)esp_timer_stop(s_reconnect_timer);   /* 未激活时返回INVALID_STATE, 无害 */
            esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000);
            break;
        }
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip: " IPSTR, IP2STR(&evt->ip_info.ip));
        s_retry_count = 0;
        s_got_ip = true;
        cube_event_publish(CUBE_EVT_WIFI_CONNECTED, NULL, 0);
    }
}

bool app_net_is_up(void)
{
    return s_got_ip;
}

bool app_net_ready(void)
{
    return s_inited;
}

bool app_net_has_credentials(void)
{
    return s_have_creds;
}

bool app_net_link_info(app_net_link_t *out)
{
    if (!s_inited || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    out->rssi = 127;
    wifi_ap_record_t rec;
    if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
        memcpy(out->ssid, rec.ssid, 32);
        out->ssid[32] = 0;
        out->rssi = rec.rssi;
    }
    if (s_got_ip && s_sta_netif != NULL) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
            snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&ip.ip));
        }
    }
    return s_got_ip;
}

void app_net_prov_guard(bool on)
{
    s_prov_window = on;
    if (on) {
        (void)esp_timer_stop(s_reconnect_timer);   /* 撤销在途重连(未激活时无害) */
    } else {
        s_retry_count = 0;
    }
}
/* 配网窗口要用的热点 / 试连 / 扫描在 app_net_ap.c(2026-11-29 架构重构: 原来这一节在这里) */

/* ==================== 启动 ==================== */

esp_err_t app_net_start(void)
{
    if (s_inited) {
        return s_have_creds ? ESP_OK : ESP_ERR_NOT_FOUND;
    }
    const esp_timer_create_args_t timer_args = {
        .callback = wifi_reconnect_cb,
        .name = "wifi_reconn",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_reconnect_timer), TAG, "timer");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");

    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&wcfg), TAG, "wifi init");
    /* 驱动的配置只在内存里(见文件头) */
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set storage");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   wifi_event_handler, NULL), TAG, "reg wifi evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                   wifi_event_handler, NULL), TAG, "reg ip evt");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode");

    /* 凭据: 我们自己存在 NVS 里的那份, 读出来交给驱动。没有 → 栈照常起着(配网也要用它),
     * 但不发起连接 */
    wifi_config_t cur_cfg;
    esp_err_t cerr = creds_load(&cur_cfg);
    if (cerr == ESP_OK) {
        esp_err_t serr = esp_wifi_set_config(WIFI_IF_STA, &cur_cfg);
        s_have_creds = (serr == ESP_OK);
        if (serr == ESP_OK) {
            ESP_LOGI(TAG, "saved credentials found, ssid=\"%.32s\"", (const char *)cur_cfg.sta.ssid);
        } else {
            ESP_LOGE(TAG, "saved credentials could not be applied: %s", esp_err_to_name(serr));
        }
    } else if (cerr == ESP_ERR_NOT_FOUND) {
        s_have_creds = false;
        ESP_LOGI(TAG, "no saved credentials (provisioning needed)");
    } else {
        s_have_creds = false;
        ESP_LOGW(TAG, "saved credentials unreadable (%s): provisioning needed",
                 esp_err_to_name(cerr));
    }
    cube_wipe(&cur_cfg, sizeof(cur_cfg));

    /* PS_NONE(esp-cube S31 实证, 沿用): PS_MIN_MODEM 的周期性唤醒/DTIM 突发使流媒体
     * 卡顿(实测数据流 5s 窗口从 868KB 掉半直至断流 14s)。esp-pod 是电池设备, 省电与
     * 流稳定的取舍留到 M5 用实测数据再定(见 docs/内存预算表 留账)。 */
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "set ps");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");
    s_inited = true;

    /* SNTP: 开机即启动, 连上网后自然同步(无网时 lwIP 按 15s 重试); 不等待首次同步 */
    esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    sc.wait_for_sync = false;
    sc.sync_cb = sntp_sync_cb;
    esp_err_t err = esp_netif_sntp_init(&sc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sntp init failed: %s (time will stay unsynced)", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "sntp started (%s)", SNTP_SERVER);
    }

    ESP_LOGI(TAG, "wifi sta started%s", s_have_creds ? ", connecting" : " (no credentials)");
    return s_have_creds ? ESP_OK : ESP_ERR_NOT_FOUND;
}
