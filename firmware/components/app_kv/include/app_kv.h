/*
 * app_kv.h —— NVS 键值存储(L2; DESIGN.md §4.1): 普通设置的读写只从这里走
 *
 * 2026-11-29 之前 NVS 的读写散在三个互不相干的模块里(装配层的设置、app_net 的 WiFi 凭据、app_ncm 的设备 id),
 * 各自 nvs_open 同一个命名空间。收口之后:
 *   - 键名、命名空间、数据格式都没变, 板上已存的数据照常能读;
 *   - 写完一律读回核对(起因是 2026-11-28 的一次教训: WiFi 驱动自己的配置存储"返回成功却没落盘");
 *   - 没存过统一报 ESP_ERR_NOT_FOUND。
 * 不在这里的: 凭据加密容器(credstore / trust 自己管自己的命名空间, 安全代码不动)。
 *
 * 线程 / 栈约定: 写 NVS 就是写闪存 —— 调用方的栈必须在内部 RAM(不能是 PSRAM 栈)。读没有限制。
 * 这里不做延迟落盘: "最后一次改动 2 秒后写一次"是设置的策略, 在 app_settings 里。
 */
#pragma once

#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_KV_NS "esp-pod"      /* 应用自己的命名空间: WiFi 凭据、设备 id、音量、亮度共用 */

/* 读: 没存过 ESP_ERR_NOT_FOUND; 存了但读不出 ESP_ERR_INVALID_STATE / 其它 */
esp_err_t app_kv_get_u8(const char *ns, const char *key, uint8_t *out);
esp_err_t app_kv_get_str(const char *ns, const char *key, char *buf, size_t cap);
/* blob: cap 是 buf 的容量; 成功时 *len(可空)是实际长度。放不下报 ESP_ERR_INVALID_SIZE */
esp_err_t app_kv_get_blob(const char *ns, const char *key, void *buf, size_t cap, size_t *len);

/* 写(立即生效); 写完读回核对, 对不上报 ESP_ERR_INVALID_STATE */
esp_err_t app_kv_set_u8(const char *ns, const char *key, uint8_t v);
esp_err_t app_kv_set_str(const char *ns, const char *key, const char *value);
esp_err_t app_kv_set_blob(const char *ns, const char *key, const void *data, size_t len);

/* 删一个键; 本来就没有也算成功 */
esp_err_t app_kv_erase(const char *ns, const char *key);

#ifdef __cplusplus
}
#endif
