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
#include "esp_http_server.h"
#include "lwip/sockets.h"       /* struct ifreq(服务只绑定热点接口) */
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cube_tasks.h"
#include "cubecore.h"
#include "app_net.h"
#include "prov_logic.h"
#include "prov_page.h"

static const char *TAG = "prov";

#define PROV_URL          "http://192.168.4.1"
#define PROV_SSID_PREFIX  "esp-pod-"
#define PROV_AP_MAX       32          /* 列表最多列多少个热点 */
#define PROV_BODY_MAX     384         /* POST 请求体上限(密码最长 64, 名字最长 32×多字节) */
#define PROV_TICK_MS      250
#define PROV_HTTPD_STACK  8192

static httpd_handle_t s_http;
static SemaphoreHandle_t s_lock;         /* 保护 s_logic / s_idle_ms(短临界) */
static prov_logic_t s_logic;
static app_net_ap_t *s_aps;              /* 最近一次扫描结果(PSRAM 懒分配; 只在 httpd 任务里访问) */
static int s_ap_count;
static uint32_t s_idle_ms;
static volatile bool s_stop_req;         /* 有任务请求关窗(httpd 任务在试连成功后) */
static volatile bool s_active;
static bool s_idle_timeout_en;
static TaskHandle_t s_task;
static bool s_evt_hooked;                  /* 已挂上总线订阅 + WiFi 事件: do_stop() 负责注销 */
static char s_ap_ssid[33];
static char s_ap_pass[64];
static prov_state_t s_published;         /* 上次发给屏幕的状态 */

/* ==================== 热点加密方式分类 ==================== */
static prov_sec_t classify(uint8_t auth)
{
    switch (auth) {
        /* wifi_authmode_t 的数值(与 ESP-IDF 一致): 0 OPEN, 1 WEP, 2 WPA_PSK, 3 WPA2_PSK,
         * 4 WPA_WPA2_PSK, 5 ENTERPRISE, 6 WPA3_PSK, 7 WPA2_WPA3_PSK, 8 WAPI_PSK, 9 OWE */
        case 0:  return PROV_SEC_OPEN;
        case 2:
        case 3:
        case 4:
        case 6:
        case 7:
        case 8:  return PROV_SEC_PSK;
        default: return PROV_SEC_UNSUPPORTED;    /* WEP、企业版、OWE、DPP…首版不支持 */
    }
}

static const char *sec_word(prov_sec_t s)
{
    switch (s) {
        case PROV_SEC_OPEN: return "open";
        case PROV_SEC_PSK:  return "psk";
        default:            return "unsupported";
    }
}

/* ==================== 事件 → 判定逻辑 ==================== */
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
    if (s_http != NULL) {
        httpd_stop(s_http);               /* 等 httpd 任务退出 */
        s_http = NULL;
    }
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

/* ==================== HTTP ==================== */
/* httpd 任务栈水位: 只在创新低时打(8KB 是初值, 用它校准) */
static void log_httpd_stack(const char *where)
{
    static uint32_t lowest = 0xFFFFFFFFu;
    unsigned hwm = (unsigned)uxTaskGetStackHighWaterMark(NULL);
    if (hwm < lowest) {
        lowest = hwm;
        ESP_LOGI(TAG, "httpd task stack high-water %u bytes (new low, at %s)", hwm, where);
    }
}

static void touch(void)
{
    if (xSemaphoreTake(s_lock, 0) == pdTRUE) {
        s_idle_ms = 0;
        xSemaphoreGive(s_lock);
    }
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

/* 一条统一的错误应答 */
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return httpd_resp_send_500(req);
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", text);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, status, json);
    free(json);
    return err;
}

/* cJSON 节点里的字符串用完清零(密码不该在堆上留到被别的分配覆盖) */
static void wipe_json_string(const cJSON *node)
{
    if (cJSON_IsString(node) && node->valuestring != NULL) {
        volatile char *v = node->valuestring;
        while (*v) *v++ = 0;
    }
}

static esp_err_t h_root(httpd_req_t *req)
{
    touch();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, prov_web_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return send_error(req, "404 Not Found", "not found");
}

static esp_err_t h_scan(httpd_req_t *req)
{
    touch();
    if (s_aps == NULL) {
        s_aps = heap_caps_calloc(PROV_AP_MAX, sizeof(app_net_ap_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_aps == NULL) return send_error(req, "503 Service Unavailable", "内存不足");
    }
    int n = app_net_scan(s_aps, PROV_AP_MAX);        /* 阻塞 2~3 秒 */
    if (n < 0) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name((esp_err_t)-n));
        return send_error(req, "503 Service Unavailable", "搜索 WiFi 失败, 请稍后重试");
    }
    s_ap_count = n;

    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) return httpd_resp_send_500(req);
    char show[33 * 3 + 1];
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_CreateObject();
        if (it == NULL) break;
        cJSON_AddStringToObject(it, "ssid", prov_sanitize_utf8(s_aps[i].ssid, strlen(s_aps[i].ssid),
                                                               show, sizeof(show)));
        cJSON_AddNumberToObject(it, "rssi", s_aps[i].rssi);
        cJSON_AddStringToObject(it, "sec", sec_word(classify(s_aps[i].auth)));
        cJSON_AddNumberToObject(it, "bars", prov_rssi_bars(s_aps[i].rssi));
        cJSON_AddItemToArray(arr, it);
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, "200 OK", json);
    free(json);
    log_httpd_stack("scan");
    return err;
}

static esp_err_t h_status(httpd_req_t *req)
{
    touch();
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return httpd_resp_send_500(req);
    char msg[96] = "";
    prov_state_t st = PROV_ST_STOPPED;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        st = s_logic.state;
        if (st == PROV_ST_FAILED) {
            prov_fail_text(s_logic.fail_reason, s_logic.fail_timeout, msg, sizeof(msg));
        } else {
            snprintf(msg, sizeof(msg), "%s", prov_state_text(st));
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_AddStringToObject(root, "state", prov_state_word(st));
    cJSON_AddStringToObject(root, "msg", msg);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, "200 OK", json);
    free(json);
    return err;
}

static esp_err_t h_creds(httpd_req_t *req)
{
    touch();
    if (req->content_len <= 0 || req->content_len > PROV_BODY_MAX) {
        return send_error(req, "400 Bad Request", "请求内容长度不对");
    }
    /* 请求体里有 WiFi 密码: 堆上收, 解析完立即清掉 */
    char *body = calloc(1, PROV_BODY_MAX + 1);
    if (body == NULL) return httpd_resp_send_500(req);
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            volatile char *v = (volatile char *)body;
            for (size_t i = 0; i < PROV_BODY_MAX + 1; i++) v[i] = 0;
            free(body);
            return ESP_FAIL;                          /* 连接断了: 没法回错误, 直接结束 */
        }
        got += (size_t)r;
    }
    body[got] = 0;

    cJSON *j = cJSON_Parse(body);
    {
        volatile char *v = (volatile char *)body;
        for (size_t i = 0; i < PROV_BODY_MAX + 1; i++) v[i] = 0;
    }
    free(body);
    if (j == NULL) return send_error(req, "400 Bad Request", "请求内容不是合法的 JSON");

    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(j, "password");
    const char *pass = (cJSON_IsString(jp) && jp->valuestring != NULL) ? jp->valuestring : "";
    const char *ssid = NULL;
    prov_sec_t sec = PROV_SEC_UNKNOWN;
    char ssid_buf[33 * 4 + 1];                        /* JSON 里的名字是 UTF-8, 最长 32 字节 */
    prov_check_t chk = PROV_OK;
    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(j, "ap");
    const cJSON *js = cJSON_GetObjectItemCaseSensitive(j, "ssid");
    if (cJSON_IsNumber(ja)) {
        int idx = ja->valueint;
        if (idx < 0 || idx >= s_ap_count) {
            chk = PROV_CHK_NO_SUCH_AP;
        } else {
            ssid = s_aps[idx].ssid;                   /* 原始字节 */
            sec = classify(s_aps[idx].auth);
        }
    } else if (cJSON_IsString(js) && js->valuestring != NULL) {
        snprintf(ssid_buf, sizeof(ssid_buf), "%s", js->valuestring);
        chk = prov_check_ssid(ssid_buf);
        ssid = ssid_buf;
    } else {
        chk = PROV_CHK_NO_AP;
    }
    if (chk == PROV_OK) chk = prov_check_sec(sec);
    if (chk == PROV_OK) chk = prov_check_pass(sec, pass);
    if (chk != PROV_OK) {
        ESP_LOGI(TAG, "submit rejected: %s", prov_check_text(chk));
        wipe_json_string(jp);
        cJSON_Delete(j);
        return send_error(req, "400 Bad Request", prov_check_text(chk));
    }

    /* 接受这次提交: 先把判定逻辑置为"试连中"(之后到来的结果才有人认领), 再发起连接 */
    bool accepted = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        accepted = prov_logic_can_submit(&s_logic);
        if (accepted) prov_logic_submit(&s_logic);
        xSemaphoreGive(s_lock);
    }
    if (!accepted) {
        wipe_json_string(jp);
        cJSON_Delete(j);
        return send_error(req, "409 Conflict", "设备正忙, 请稍后再试");
    }
    esp_err_t terr = app_net_try_credentials(ssid, pass);
    ssid_buf[0] = 0;                                  /* 清掉栈上的热点名副本 */
    wipe_json_string(jp);                             /* 释放前把请求里的密码清零 */
    cJSON_Delete(j);
    if (terr != ESP_OK) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            (void)prov_logic_result_disconnected(&s_logic, 0);   /* 回到"失败, 可重试" */
            xSemaphoreGive(s_lock);
        }
        ESP_LOGW(TAG, "try failed: %s", esp_err_to_name(terr));
        return send_error(req, "503 Service Unavailable", "设备没能发起连接, 请稍后重试");
    }

    /* 等结果(超时由 prov 任务的 tick 判定; 这里多等 3 秒余量) */
    prov_state_t st = PROV_ST_CONNECTING;
    char msg[96] = "";
    for (int waited = 0; waited < CONFIG_ESP_POD_PROV_CONNECT_TIMEOUT_MS + 3000; waited += 100) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            st = s_logic.state;
            bool final = prov_logic_is_final(&s_logic);
            if (final && st == PROV_ST_FAILED) {
                prov_fail_text(s_logic.fail_reason, s_logic.fail_timeout, msg, sizeof(msg));
            }
            xSemaphoreGive(s_lock);
            if (final) break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (st == PROV_ST_SUCCESS) {
        /* 先把凭据存进 NVS, 再答复手机: 存不上就如实说(这次连上了, 但下次开机还得重新配)。
         * 2026-11-28 改: 原先是先答复"成功"再存, 结果那次存储返回了成功却没落盘, 手机上
         * 显示一切正常, 重启后凭据却没了(见 app_net.c 文件头) */
        esp_err_t cerr = app_net_commit_credentials();
        s_stop_req = true;
        if (s_task != NULL) xTaskNotifyGive(s_task);
        log_httpd_stack("creds");
        if (cerr != ESP_OK) {
            ESP_LOGE(TAG, "connected, but saving credentials failed: %s", esp_err_to_name(cerr));
            return send_error(req, "200 OK", "已连上, 但设备没能保存 WiFi 信息, 请重新配一次");
        }
        return send_json(req, "200 OK", "{\"ok\":true}");
    }
    if (st != PROV_ST_FAILED) {
        ESP_LOGW(TAG, "no result within %d ms", CONFIG_ESP_POD_PROV_CONNECT_TIMEOUT_MS + 3000);
        return send_error(req, "504 Gateway Timeout", "连接超时, 没有收到路由器的答复");
    }
    ESP_LOGI(TAG, "connect failed: %s", msg);
    esp_err_t r = send_error(req, "200 OK", msg);     /* 连接失败对 HTTP 是正常答复, 原因在 error 里 */
    log_httpd_stack("creds");
    return r;
}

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

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = PROV_HTTPD_STACK;                /* 扫描 + JSON 解析 + 写 NVS */
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 8;
    cfg.send_wait_timeout = 4;
    /* 只在热点接口上提供服务: 这个接口能提交 WiFi 配置, 不该让别的网络里的人访问到 */
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    esp_netif_t *ap_if = app_net_ap_netif();
    if (ap_if != NULL && esp_netif_get_netif_impl_name(ap_if, ifr.ifr_name) == ESP_OK) {
        cfg.if_name = &ifr;                           /* 只在 httpd_start 期间被引用 */
    }
    err = httpd_start(&s_http, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start: %s", esp_err_to_name(err));
        (void)app_net_ap_disable();
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/api/scan",   .method = HTTP_GET,  .handler = h_scan,   .user_ctx = NULL },
        { .uri = "/api/status", .method = HTTP_GET,  .handler = h_status, .user_ctx = NULL },
        { .uri = "/api/creds",  .method = HTTP_POST, .handler = h_creds,  .user_ctx = NULL },
        { .uri = "/",           .method = HTTP_GET,  .handler = h_root,   .user_ctx = NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_http, &uris[i]);
        if (err != ESP_OK) break;
    }
    if (err == ESP_OK) err = httpd_register_err_handler(s_http, HTTPD_404_NOT_FOUND, h_404);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd handlers: %s", esp_err_to_name(err));
        httpd_stop(s_http);
        s_http = NULL;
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
