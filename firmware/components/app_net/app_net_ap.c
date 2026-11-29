/*
 * app_net_ap.c —— 配网窗口要用的 WiFi 操作(2026-11-29 架构重构批次 E 从 app_net.c 拆出; 函数体没变):
 * 热点开关、用一组凭据试连、提交 / 放弃试连、扫描周边热点。射频状态的流转见 app_net.c 文件头。
 * 调用方是配网服务(app_prov_web)和启动流程。
 */
#include "app_net_internal.h"

#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wifi.h"

#include "cubecore.h"              /* cube_wipe */

static const char *TAG = "net";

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
    cube_wipe(&ap, sizeof(ap));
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
    cube_wipe(&cfg, sizeof(cfg));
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
    cube_wipe(&cur, sizeof(cur));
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
