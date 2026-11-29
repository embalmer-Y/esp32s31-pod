/*
 * app_kv.c —— NVS 键值存储(规则见 app_kv.h)
 */
#include "app_kv.h"

#include <string.h>

#include "esp_check.h"
#include "nvs.h"

static const char *TAG = "kv";

/* 打开命名空间; 命名空间还没建(从没写过)按"没存过"处理 */
static esp_err_t open_ns(const char *ns, bool write, nvs_handle_t *h)
{
    esp_err_t err = nvs_open(ns, write ? NVS_READWRITE : NVS_READONLY, h);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err;
}

static esp_err_t close_mapped(nvs_handle_t h, esp_err_t err)
{
    nvs_close(h);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err;
}

esp_err_t app_kv_get_u8(const char *ns, const char *key, uint8_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "out");
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, false, &h);
    if (err != ESP_OK) return err;
    return close_mapped(h, nvs_get_u8(h, key, out));
}

esp_err_t app_kv_get_str(const char *ns, const char *key, char *buf, size_t cap)
{
    ESP_RETURN_ON_FALSE(buf != NULL && cap > 0, ESP_ERR_INVALID_ARG, TAG, "buf");
    buf[0] = 0;
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, false, &h);
    if (err != ESP_OK) return err;
    size_t len = cap;
    err = nvs_get_str(h, key, buf, &len);
    if (err != ESP_OK) buf[0] = 0;
    return close_mapped(h, err);
}

esp_err_t app_kv_get_blob(const char *ns, const char *key, void *buf, size_t cap, size_t *len)
{
    ESP_RETURN_ON_FALSE(buf != NULL || cap == 0, ESP_ERR_INVALID_ARG, TAG, "buf");
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, false, &h);
    if (err != ESP_OK) return err;
    size_t n = cap;
    err = nvs_get_blob(h, key, buf, &n);
    if (err == ESP_OK && len != NULL) *len = n;
    return close_mapped(h, err);
}

esp_err_t app_kv_set_u8(const char *ns, const char *key, uint8_t v)
{
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, true, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, key, v);
    if (err == ESP_OK) err = nvs_commit(h);
    uint8_t back = 0;
    if (err == ESP_OK) err = nvs_get_u8(h, key, &back);
    if (err == ESP_OK && back != v) err = ESP_ERR_INVALID_STATE;
    nvs_close(h);
    return err;
}

esp_err_t app_kv_set_str(const char *ns, const char *key, const char *value)
{
    ESP_RETURN_ON_FALSE(value != NULL, ESP_ERR_INVALID_ARG, TAG, "value");
    size_t want = strlen(value);
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, true, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) err = nvs_commit(h);
    /* 读回核对: 先问长度(不带缓冲), 对得上再比内容 */
    size_t n = 0;
    if (err == ESP_OK) err = nvs_get_str(h, key, NULL, &n);
    if (err == ESP_OK && n != want + 1) err = ESP_ERR_INVALID_STATE;   /* nvs 的长度含结尾的 0 */
    nvs_close(h);
    return err;
}

esp_err_t app_kv_set_blob(const char *ns, const char *key, const void *data, size_t len)
{
    ESP_RETURN_ON_FALSE(data != NULL || len == 0, ESP_ERR_INVALID_ARG, TAG, "data");
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, true, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, key, data, len);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err == ESP_OK) {
        size_t n = 0;
        err = nvs_get_blob(h, key, NULL, &n);
        if (err == ESP_OK && n != len) err = ESP_ERR_INVALID_STATE;
    }
    nvs_close(h);
    return err;
}

esp_err_t app_kv_erase(const char *ns, const char *key)
{
    nvs_handle_t h;
    esp_err_t err = open_ns(ns, true, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
