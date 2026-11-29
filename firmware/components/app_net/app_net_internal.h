/*
 * app_net_internal.h —— WiFi 管理组件的内部约定(私有: 只在 app_net 内用; 2026-11-29 架构重构批次 E 拆出)
 *
 * 这个组件管三件事, 原来都在一个 580 行的 app_net.c 里, 现在分三个文件:
 *   app_net.c        STA 连接: 初始化、事件处理、断线重连、SNTP、状态查询
 *   app_net_creds.c  WiFi 凭据的持久化(自己的 NVS 键, 经 app_kv; 写完读回核对)
 *   app_net_ap.c     配网窗口要用的: 热点开关、用一组凭据试连、提交 / 放弃试连、扫描周边热点
 * 三件事共用下面这一组状态(WiFi 事件处理器要同时看"有没有凭据 / 在不在窗口期 / 在不在试连"),
 * 变量的名字与并发语义都没变。文件头的"重连策略"和"配网窗口的射频状态机"两段说明仍在 app_net.c。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "esp_timer.h"
#include "esp_netif.h"

#include "esp_wifi.h"             /* wifi_config_t */

#include "app_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 重连节奏(esp-cube 口径): 指数退避 2s → 最多 32s。流媒体重连风暴容易触发服务端限流 */
#define WIFI_RETRY_MS_BASE  2000
#define WIFI_RETRY_MAX_SHIFT 4      /* 最大退避 = 基准 × 2^4 = 32s */
#define AP_SCAN_MAX 32               /* 一次扫描最多保留多少个热点 */

/* WiFi 凭据存在我们自己的 NVS 键里: 命名空间是 app_kv 的 APP_KV_NS, 键名不变 */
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

/* ==================== 共享的状态(定义在 app_net.c) ==================== */
extern esp_timer_handle_t s_reconnect_timer;
extern volatile int  s_retry_count;
extern volatile bool s_got_ip;         /* STA 已获 IP */
extern volatile bool s_inited;
extern volatile bool s_have_creds;     /* 有一组已保存的凭据(= NVS 里有, 且已交给驱动) */
extern volatile bool s_prov_window;    /* 配网窗口期, 抑制自动重连 */
extern esp_netif_t  *s_sta_netif;      /* STA 接口 */
extern esp_netif_t  *s_ap_netif;       /* 热点接口(建一次, 常驻) */
extern volatile bool s_ap_on;
extern volatile bool s_trying;         /* 一次试连进行中(发起到提交/失败) */
extern volatile bool s_try_pending;    /* 自开机起发起过还没提交的试连: 驱动内存里的配置不是已保存的那份 */

/* app_net_creds.c */
/* 读出已保存的凭据, 填成 STA 配置交给驱动(没有就把驱动的配置清空); 顺手更新 s_have_creds */
void apply_saved_credentials(void);
/* 读出已保存的凭据到 STA 配置(ESP_OK / ESP_ERR_NOT_FOUND = 没存过 / 其它 = 读不出); 写一组凭据进 NVS
 * (写完读回核对)。app_net.c 的启动和 app_net_ap.c 的"提交试连"要用 */
esp_err_t creds_load(wifi_config_t *cfg);
esp_err_t creds_save(const wifi_config_t *cfg);

/* app_net.c */
/* 配网窗口配套: 抑制 / 恢复 STA 自动重连 —— 窗口期热点与网页服务接管射频状态机, 不抢连、不排重连 */
void app_net_prov_guard(bool on);

#ifdef __cplusplus
}
#endif
