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
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cubecore.h"

static const char *TAG = "net";

/* 重连节奏(esp-cube 口径): 指数退避 2s → 最多 32s。流媒体重连风暴容易触发服务端限流 */
#define WIFI_RETRY_MS_BASE  2000
#define WIFI_RETRY_MAX_SHIFT 4      /* 最大退避 = 基准 × 2^4 = 32s */

#define SNTP_SERVER "ntp.aliyun.com"  /* 国内可靠(esp-cube 口径); LWIP_SNTP_MAX_SERVERS=1 */

#define AP_SCAN_MAX 32               /* 一次扫描最多保留多少个热点 */

/* WiFi 凭据存在我们自己的 NVS 键里(见文件头) */
#define CRED_NVS_NS    "esp-pod"
#define CRED_NVS_KEY   "wifi_sta"
#define CRED_MAGIC     0x31574643u   /* "CFW1" */

typedef struct {
    uint32_t magic;
    uint8_t  ssid_len;               /* 1~32 */
    uint8_t  pass_len;               /* 0~64(64 字节的十六进制密钥结尾没有 0) */
    uint16_t reserved;
    uint8_t  ssid[32];
    uint8_t  password[64];
} wifi_cred_t;

static esp_timer_handle_t s_reconnect_timer;
static volatile int s_retry_count = 0;
static volatile bool s_got_ip;         /* STA 已获 IP */
static volatile bool s_inited;
static volatile bool s_have_creds;     /* 有一组已保存的凭据(= NVS 里有, 且已交给驱动) */
static volatile bool s_prov_window;    /* 配网窗口期, 抑制自动重连 */
static esp_netif_t *s_sta_netif;       /* STA 接口 */
static esp_netif_t *s_ap_netif;        /* 热点接口(建一次, 常驻) */
static volatile bool s_ap_on;
static volatile bool s_trying;         /* 一次试连进行中(发起到提交/失败) */
static volatile bool s_try_pending;    /* 自开机起发起过还没提交的试连: 驱动内存里的配置不是已保存的那份 */

/* 栈上出现过密码的副本用完即清(经 volatile 逐字节写, 防止被优化掉) */
static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

/* ==================== WiFi 凭据的持久化 ==================== */

/* 把 STA 配置里的热点名和密码存进 NVS, 写完读回核对 */
static esp_err_t creds_save(const wifi_config_t *cfg)
{
    size_t sl = strnlen((const char *)cfg->sta.ssid, sizeof(cfg->sta.ssid));
    size_t pl = strnlen((const char *)cfg->sta.password, sizeof(cfg->sta.password));
    if (sl == 0) return ESP_ERR_INVALID_ARG;

    wifi_cred_t c;
    memset(&c, 0, sizeof(c));
    c.magic = CRED_MAGIC;
    c.ssid_len = (uint8_t)sl;
    c.pass_len = (uint8_t)pl;
    memcpy(c.ssid, cfg->sta.ssid, sl);
    memcpy(c.password, cfg->sta.password, pl);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CRED_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, CRED_NVS_KEY, &c, sizeof(c));
        if (err == ESP_OK) err = nvs_commit(h);
        if (err == ESP_OK) {
            wifi_cred_t back;
            size_t len = sizeof(back);
            err = nvs_get_blob(h, CRED_NVS_KEY, &back, &len);
            if (err == ESP_OK && (len != sizeof(back) || memcmp(&back, &c, sizeof(c)) != 0)) {
                err = ESP_ERR_INVALID_STATE;
            }
            wipe(&back, sizeof(back));
        }
        nvs_close(h);
    }
    wipe(&c, sizeof(c));
    return err;
}

/* 读出已保存的凭据, 填成 STA 配置(其余字段保持 0 = 驱动默认)。
 * ESP_ERR_NOT_FOUND = 没存过; ESP_ERR_INVALID_STATE = 存了但读不懂 */
static esp_err_t creds_load(wifi_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    nvs_handle_t h;
    esp_err_t err = nvs_open(CRED_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_ERR_NOT_FOUND : err;

    wifi_cred_t c;
    size_t len = sizeof(c);
    err = nvs_get_blob(h, CRED_NVS_KEY, &c, &len);
    nvs_close(h);
    if (err == ESP_OK &&
        (len != sizeof(c) || c.magic != CRED_MAGIC || c.ssid_len == 0 || c.ssid_len > 32 ||
         c.pass_len > 64)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) {
        memcpy(cfg->sta.ssid, c.ssid, c.ssid_len);
        memcpy(cfg->sta.password, c.password, c.pass_len);
    }
    wipe(&c, sizeof(c));
    return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_ERR_NOT_FOUND : err;
}

/* 把已保存的凭据交给驱动(没有就清空驱动里的配置)。调用方负责保证此刻适合 set_config */
static void apply_saved_credentials(void)
{
    wifi_config_t cfg;
    esp_err_t err = creds_load(&cfg);
    if (err == ESP_OK) {
        esp_err_t serr = esp_wifi_set_config(WIFI_IF_STA, &cfg);
        s_have_creds = (serr == ESP_OK);
        if (serr == ESP_OK) {
            ESP_LOGI(TAG, "saved credentials applied");
        } else {
            ESP_LOGE(TAG, "applying saved credentials failed: %s", esp_err_to_name(serr));
        }
    } else {
        wifi_config_t empty = { 0 };
        esp_err_t serr = esp_wifi_set_config(WIFI_IF_STA, &empty);
        s_have_creds = false;
        ESP_LOGI(TAG, "no saved credentials (%s); driver config cleared (%s)", esp_err_to_name(err),
                 esp_err_to_name(serr));
    }
    wipe(&cfg, sizeof(cfg));
}

esp_err_t app_net_forget_credentials(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CRED_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_key(h, CRED_NVS_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) return err;
    s_try_pending = false;
    if (s_inited) {
        (void)esp_wifi_disconnect();            /* 先断开, 再清配置 */
        wifi_config_t empty = { 0 };
        (void)esp_wifi_set_config(WIFI_IF_STA, &empty);
    }
    s_have_creds = false;
    ESP_LOGI(TAG, "saved credentials erased");
    return ESP_OK;
}

esp_err_t app_net_save_dummy_credentials(void)
{
    static const char ssid[] = "esp-pod-test";
    static const char pass[] = "dummy-pass-123";
    wifi_config_t cfg = { 0 };
    memcpy(cfg.sta.ssid, ssid, sizeof(ssid) - 1);
    memcpy(cfg.sta.password, pass, sizeof(pass) - 1);
    esp_err_t err = creds_save(&cfg);
    wipe(&cfg, sizeof(cfg));
    return err;
}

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

esp_err_t app_net_wait_up(int timeout_ms)
{
    int waited = 0;
    while (!s_got_ip && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    return s_got_ip ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* ==================== 配网窗口 ==================== */

esp_netif_t *app_net_ap_netif(void)
{
    return s_ap_on ? s_ap_netif : NULL;
}

bool app_net_ap_is_up(void)
{
    return s_ap_on;
}

esp_err_t app_net_ap_enable(const char *ssid, const char *password, uint8_t max_conn)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (ssid == NULL) return ESP_ERR_INVALID_ARG;
    size_t sl = strlen(ssid);
    size_t pl = (password != NULL) ? strlen(password) : 0;
    if (sl == 0 || sl > 32 || (pl != 0 && (pl < 8 || pl > 63))) return ESP_ERR_INVALID_ARG;
    if (s_ap_on) return ESP_OK;

    /* 先立旗再停网: 停 WiFi 产生的断开事件不会排重连 */
    app_net_prov_guard(true);
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGE(TAG, "ap enable: wifi stop %s", esp_err_to_name(err));
        return err;
    }

    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();   /* 自带 DHCP 服务器, 192.168.4.1 */
        if (s_ap_netif == NULL) return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "set mode apsta");

    wifi_config_t ap = { 0 };
    memcpy(ap.ap.ssid, ssid, sl);
    if (pl > 0) memcpy(ap.ap.password, password, pl);
    ap.ap.channel = 1;                       /* 与 STA 同频段; 试连后热点会跟着 STA 的信道走 */
    ap.ap.authmode = (pl > 0) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ap.ap.max_connection = max_conn;
    ap.ap.pmf_cfg.required = false;          /* 只用 WPA2, 兼容旧手机 */
    ap.ap.pmf_cfg.capable = false;
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    wipe(&ap, sizeof(ap));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap enable: set ap config %s", esp_err_to_name(err));
        return err;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");
    s_ap_on = true;
    ESP_LOGI(TAG, "soft-AP starting: ssid=\"%s\" (%s), max %u stations", ssid,
             (pl > 0) ? "WPA2" : "open", (unsigned)max_conn);
    return ESP_OK;
}

esp_err_t app_net_ap_disable(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (!s_ap_on) return ESP_OK;

    esp_err_t err = esp_wifi_stop();         /* 会断开 STA 已有的连接(切模式要求先停) */
    if (err == ESP_OK || err == ESP_ERR_WIFI_NOT_STARTED) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (s_try_pending) {
            /* 这次窗口里的试连没有提交(密码错了、或提交失败): 驱动内存里现在是不是已保存的
             * 那组凭据, 换回去 —— 原先的做法是重启设备, 现在不用了 */
            s_try_pending = false;
            s_trying = false;
            s_retry_count = 0;
            apply_saved_credentials();
        }
    }
    s_ap_on = false;
    app_net_prov_guard(false);               /* 恢复重连语义; 起网后 STA_START 触发自动连接 */
    esp_err_t serr = esp_wifi_start();
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "ap disable: wifi start %s", esp_err_to_name(serr));
    }
    ESP_LOGI(TAG, "soft-AP stopped (%s)", esp_err_to_name(err == ESP_OK ? serr : err));
    return (err != ESP_OK) ? err : serr;
}

esp_err_t app_net_try_credentials(const char *ssid, const char *password)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (ssid == NULL || password == NULL) return ESP_ERR_INVALID_ARG;
    size_t sl = strlen(ssid);
    size_t pl = strlen(password);
    if (sl == 0 || sl > 32 || pl > 64) return ESP_ERR_INVALID_ARG;
    if (s_trying) return ESP_ERR_INVALID_STATE;

    /* 驱动全程只改内存配置(见文件头): 试连失败的凭据不会覆盖 NVS 里能用的那组 */
    esp_err_t err;
    wifi_config_t cfg = { 0 };
    memcpy(cfg.sta.ssid, ssid, sl);
    if (pl > 0) memcpy(cfg.sta.password, password, pl);
    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    wipe(&cfg, sizeof(cfg));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "provisioning try: set config %s", esp_err_to_name(err));
        return err;
    }

    app_net_prov_guard(true);                /* 窗口期不自动重连: 一次试连只出一个结果 */
    s_trying = true;
    s_try_pending = true;
    s_got_ip = false;
    s_retry_count = 0;
    ESP_LOGI(TAG, "provisioning try: ssid=\"%s\"", ssid);
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        s_trying = false;
        ESP_LOGE(TAG, "provisioning try: connect %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t app_net_commit_credentials(void)
{
    if (!s_trying || !s_got_ip) return ESP_ERR_INVALID_STATE;

    wifi_config_t cur = { 0 };
    esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &cur);
    if (err != ESP_OK) return err;
    char ssid[33];
    memcpy(ssid, cur.sta.ssid, 32);
    ssid[32] = 0;
    err = creds_save(&cur);
    wipe(&cur, sizeof(cur));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "provisioning commit failed: %s", esp_err_to_name(err));
        return err;
    }
    s_trying = false;
    s_try_pending = false;
    s_have_creds = true;
    s_retry_count = 0;
    ESP_LOGI(TAG, "credentials saved to nvs (read back and verified), ssid=\"%s\"", ssid);
    return ESP_OK;
}

void app_net_abort_try(void)
{
    if (!s_trying) return;
    s_trying = false;                       /* 之后的断开通知按"本来就没在连"处理 */
    (void)esp_wifi_disconnect();            /* 让驱动停止这次连接尝试 */
    ESP_LOGI(TAG, "provisioning try aborted");
}

int app_net_scan(app_net_ap_t *out, int max)
{
    if (!s_inited || out == NULL || max <= 0) return -(int)ESP_ERR_INVALID_ARG;
    if (max > AP_SCAN_MAX) max = AP_SCAN_MAX;
    if (s_trying) return -(int)ESP_ERR_WIFI_STATE;      /* 连接中不能扫 */

    /* 驱动把结果拷进来; 记录结构很大(每条 100B+), 缓冲放 PSRAM */
    wifi_ap_record_t *recs = heap_caps_calloc((size_t)max, sizeof(wifi_ap_record_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (recs == NULL) return -(int)ESP_ERR_NO_MEM;

    wifi_scan_config_t sc = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .max_scan_ap_num = (uint8_t)max,
    };
    sc.scan_time.active.min = 100;
    sc.scan_time.active.max = 120;
    esp_err_t err = esp_wifi_scan_start(&sc, true);     /* 阻塞到扫完(约 2~3 秒) */
    uint16_t n = 0;
    if (err == ESP_OK) {
        n = (uint16_t)max;
        err = esp_wifi_scan_get_ap_records(&n, recs);   /* 取出即释放驱动里的结果 */
    } else {
        (void)esp_wifi_clear_ap_list();
    }
    if (err != ESP_OK) {
        free(recs);
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        return -(int)err;
    }

    /* 去重(同名只留第一条 —— 驱动已按信号强度降序给出)并拷出 */
    int count = 0;
    for (uint16_t i = 0; i < n && count < max; i++) {
        const wifi_ap_record_t *r = &recs[i];
        if (r->ssid[0] == 0) continue;                   /* 隐藏热点不在列表里(首版不支持) */
        bool dup = false;
        for (int j = 0; j < count; j++) {
            if (strcmp(out[j].ssid, (const char *)r->ssid) == 0) { dup = true; break; }
        }
        if (dup) continue;
        app_net_ap_t *o = &out[count++];
        memcpy(o->ssid, r->ssid, 32);
        o->ssid[32] = 0;
        o->rssi = r->rssi;
        o->auth = (uint8_t)r->authmode;
        o->channel = r->primary;
    }
    free(recs);
    /* 保险: 再按信号强度排一次(稳定的插入排序) */
    for (int i = 1; i < count; i++) {
        app_net_ap_t key = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].rssi < key.rssi) { out[j + 1] = out[j]; j--; }
        out[j + 1] = key;
    }
    ESP_LOGI(TAG, "scan: %u found, %d unique listed", (unsigned)n, count);
    return count;
}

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
    wipe(&cur_cfg, sizeof(cur_cfg));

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
