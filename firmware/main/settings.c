/*
 * settings.c —— 用户设置的保存(规则见 settings.h)
 *
 * 存在 NVS 命名空间 "esp-pod"(与 WiFi 凭据、设备 id 同一个命名空间, 不同的键), 每项 1 字节。
 */
#include "settings.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "settings";

#define NVS_NS          "esp-pod"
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

static int clamp100(int v)
{
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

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

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        if (wv) err = nvs_set_u8(h, KEY_VOLUME, (uint8_t)vol);
        if (err == ESP_OK && wb) err = nvs_set_u8(h, KEY_BRIGHTNESS, (uint8_t)bri);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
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

esp_err_t settings_init(void)
{
    s_vol = CONFIG_ESP_POD_DEFAULT_VOLUME;
    s_bri = CONFIG_ESP_POD_LCD_BRIGHTNESS;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, KEY_VOLUME, &v) == ESP_OK) s_vol = clamp100(v);
        if (nvs_get_u8(h, KEY_BRIGHTNESS, &v) == ESP_OK) s_bri = clamp100(v);
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "read failed: %s (using defaults)", esp_err_to_name(err));
    }

    const esp_timer_create_args_t ta = {
        .name = "settings_save", .callback = save_cb,
    };
    err = esp_timer_create(&ta, &s_save_timer);
    if (err != ESP_OK) ESP_LOGW(TAG, "save timer: %s (changes will not be saved)", esp_err_to_name(err));

    ESP_LOGI(TAG, "volume=%d brightness=%d", s_vol, s_bri);
    return err;
}

int settings_volume(void)
{
    int v;
    taskENTER_CRITICAL(&s_lock);
    v = s_vol;
    taskEXIT_CRITICAL(&s_lock);
    return v;
}

int settings_brightness(void)
{
    int v;
    taskENTER_CRITICAL(&s_lock);
    v = s_bri;
    taskEXIT_CRITICAL(&s_lock);
    return v;
}

void settings_set_volume(int percent)
{
    taskENTER_CRITICAL(&s_lock);
    s_vol = clamp100(percent);
    s_dirty_vol = true;
    taskEXIT_CRITICAL(&s_lock);
    save_later(SETTINGS_SAVE_DELAY_MS);
}

void settings_set_brightness(int percent)
{
    taskENTER_CRITICAL(&s_lock);
    s_bri = clamp100(percent);
    s_dirty_bri = true;
    taskEXIT_CRITICAL(&s_lock);
    save_later(SETTINGS_SAVE_DELAY_MS);
}

bool settings_dirty(void)
{
    bool d;
    taskENTER_CRITICAL(&s_lock);
    d = s_dirty_vol || s_dirty_bri;
    taskEXIT_CRITICAL(&s_lock);
    return d;
}

void settings_save_now(void)
{
    if (!settings_dirty()) return;
    save_later(0);
}
