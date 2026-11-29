/*
 * app_net_creds.c —— WiFi 凭据的持久化(2026-11-29 架构重构批次 E 从 app_net.c 拆出; 函数体没变)
 *
 * 存在我们自己的 NVS 键里(经 app_kv, 写完读回核对), 开机时读出来交给驱动; 驱动的配置存储全程是
 * WIFI_STORAGE_RAM。为什么不靠驱动自己的存储: 见 app_net.c 文件头(2026-11-28 的教训)。
 * 栈上出现过密码的副本用完即清(cube_wipe)。
 */
#include "app_net_internal.h"

#include <string.h>

#include "esp_log.h"
#include "esp_wifi.h"

#include "cubecore.h"              /* cube_wipe */
#include "app_kv.h"

static const char *TAG = "net";

/* ==================== WiFi 凭据的持久化 ==================== */

esp_err_t creds_save(const wifi_config_t *cfg)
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

    esp_err_t err = app_kv_set_blob(APP_KV_NS, CRED_NVS_KEY, &c, sizeof(c));
    if (err == ESP_OK) {                      /* 再读回来逐字节比一遍(app_kv 只核对了长度) */
        wifi_cred_t back;
        size_t len = 0;
        err = app_kv_get_blob(APP_KV_NS, CRED_NVS_KEY, &back, sizeof(back), &len);
        if (err == ESP_OK && (len != sizeof(back) || memcmp(&back, &c, sizeof(c)) != 0)) {
            err = ESP_ERR_INVALID_STATE;
        }
        cube_wipe(&back, sizeof(back));
    }
    cube_wipe(&c, sizeof(c));
    return err;
}

/* 读出已保存的凭据, 填成 STA 配置(其余字段保持 0 = 驱动默认)。
 * ESP_ERR_NOT_FOUND = 没存过; ESP_ERR_INVALID_STATE = 存了但读不懂 */
esp_err_t creds_load(wifi_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    wifi_cred_t c;
    size_t len = 0;
    esp_err_t err = app_kv_get_blob(APP_KV_NS, CRED_NVS_KEY, &c, sizeof(c), &len);
    if (err == ESP_OK &&
        (len != sizeof(c) || c.magic != CRED_MAGIC || c.ssid_len == 0 || c.ssid_len > 32 ||
         c.pass_len > 64)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) {
        memcpy(cfg->sta.ssid, c.ssid, c.ssid_len);
        memcpy(cfg->sta.password, c.password, c.pass_len);
    }
    cube_wipe(&c, sizeof(c));
    return err;
}

/* 把已保存的凭据交给驱动(没有就清空驱动里的配置)。调用方负责保证此刻适合 set_config */
void apply_saved_credentials(void)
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
    cube_wipe(&cfg, sizeof(cfg));
}

esp_err_t app_net_forget_credentials(void)
{
    esp_err_t err = app_kv_erase(APP_KV_NS, CRED_NVS_KEY);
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
    cube_wipe(&cfg, sizeof(cfg));
    return err;
}
