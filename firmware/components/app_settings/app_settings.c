/*
 * app_settings.c —— 用户设置的保存(规则见 app_settings.h)
 *
 * 存在 NVS 命名空间 "esp-pod"(app_kv 的 APP_KV_NS: 与 WiFi 凭据、设备 id 同一个命名空间, 不同的键), 每项 1 字节。
 * (2026-11-29 从 main/settings.c 搬到 L2: 它是系统服务, 不该住在装配层。)
 */
#include "app_settings.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app_kv.h"
#include "cube_util.h"
#include "sdkconfig.h"

static const char *TAG = "settings";     /* 日志标签沿用: 台账和验证脚本都认这一行 */

#define KEY_VOLUME      "volume"
#define KEY_BRIGHTNESS  "brightness"
#define SAVE_RETRY_MS   30000         /* 写失败后的重试间隔 */

/* 值与"脏"标志: 设置者可能是任何任务(板级监测 / 控制台 / LVGL), 落盘在定时器任务 → 一小段临界区 */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static int      s_vol;
static int      s_bri;
static bool     s_dirty_vol;
static bool     s_dirty_bri;

static esp_timer_handle_t s_save_timer;

static void save_later(uint32_t delay_ms);

/* 写 NVS(定时器任务上下文)。返回是否全部写成功 */
static bool save_now(void)
{
    int vol, bri;
    bool wv, wb;
    taskENTER_CRITICAL(&s_lock);
    vol = s_vol;
    bri = s_bri;
    wv = s_dirty_vol;
    wb = s_dirty_bri;
    taskEXIT_CRITICAL(&s_lock);
    if (!wv && !wb) return true;

    esp_err_t err = ESP_OK;
    if (wv) err = app_kv_set_u8(APP_KV_NS, KEY_VOLUME, (uint8_t)vol);
    if (err == ESP_OK && wb) err = app_kv_set_u8(APP_KV_NS, KEY_BRIGHTNESS, (uint8_t)bri);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save failed: %s (retry in %d ms)", esp_err_to_name(err), SAVE_RETRY_MS);
        save_later(SAVE_RETRY_MS);     /* 脏标志留着, 过一会儿再写 */
        return false;
    }
    taskENTER_CRITICAL(&s_lock);
    s_dirty_vol = false;
    s_dirty_bri = false;
    taskEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "saved volume=%d brightness=%d (esp_timer stack free %u bytes)",
             vol, bri, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return true;
}

static void save_cb(void *arg)
{
    (void)arg;
    (void)save_now();
}

/* 安排一次落盘: delay_ms = 0 马上写, 否则从现在起顺延这么多毫秒 */
static void save_later(uint32_t delay_ms)
{
    if (s_save_timer == NULL) return;
    esp_timer_stop(s_save_timer);     /* 没在计时也无妨 */
    esp_err_t err = esp_timer_start_once(s_save_timer, (uint64_t)delay_ms * 1000);
    if (err != ESP_OK) ESP_LOGW(TAG, "save timer: %s", esp_err_to_name(err));
}

esp_err_t app_settings_init(void)
{
    s_vol = CONFIG_ESP_POD_DEFAULT_VOLUME;
    s_bri = CONFIG_ESP_POD_LCD_BRIGHTNESS;

    uint8_t v = 0;
    if (app_kv_get_u8(APP_KV_NS, KEY_VOLUME, &v) == ESP_OK) s_vol = cube_clamp(v, 0, 100);
    if (app_kv_get_u8(APP_KV_NS, KEY_BRIGHTNESS, &v) == ESP_OK) s_bri = cube_clamp(v, 0, 100);
    ESP_LOGI(TAG, "volume=%d brightness=%d", s_vol, s_bri);

    const esp_timer_create_args_t ta = {
        .name = "settings_save", .callback = save_cb,
    };
    esp_err_t err = esp_timer_create(&ta, &s_save_timer);
    if (err != ESP_OK) ESP_LOGW(TAG, "save timer: %s (changes will not be saved)", esp_err_to_name(err));
    return err;
}

int app_settings_volume(void)
{
    int v;
    taskENTER_CRITICAL(&s_lock);
    v = s_vol;
    taskEXIT_CRITICAL(&s_lock);
    return v;
}

int app_settings_brightness(void)
{
    int v;
    taskENTER_CRITICAL(&s_lock);
    v = s_bri;
    taskEXIT_CRITICAL(&s_lock);
    return v;
}

void app_settings_set_volume(int percent)
{
    taskENTER_CRITICAL(&s_lock);
    s_vol = cube_clamp(percent, 0, 100);
    s_dirty_vol = true;
    taskEXIT_CRITICAL(&s_lock);
    save_later(APP_SETTINGS_SAVE_DELAY_MS);
}

void app_settings_set_brightness(int percent)
{
    taskENTER_CRITICAL(&s_lock);
    s_bri = cube_clamp(percent, 0, 100);
    s_dirty_bri = true;
    taskEXIT_CRITICAL(&s_lock);
    save_later(APP_SETTINGS_SAVE_DELAY_MS);
}

bool app_settings_dirty(void)
{
    bool d;
    taskENTER_CRITICAL(&s_lock);
    d = s_dirty_vol || s_dirty_bri;
    taskEXIT_CRITICAL(&s_lock);
    return d;
}

void app_settings_save_now(void)
{
    if (!app_settings_dirty()) return;
    save_later(0);
}
