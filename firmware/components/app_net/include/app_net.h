/*
 * app_net.h —— WiFi 管理(STA 自动重连 + 配网窗口用的热点/试连/扫描) + SNTP 校时
 *
 * 搬自 esp-cube app_net.c, 改动: 凭据不再来自 Kconfig —— 由配网页填一次, 存进设备自己的 NVS 键
 * (命名空间 "esp-pod"、键 "wifi_sta"; DESIGN.md §5.1: 之后开机直接连; 不走 WiFi 驱动的配置存储,
 * 原因见 app_net.c 文件头); 去掉蓝牙让射频的逻辑; 加入 SNTP(校时从 esp-cube 的助理业务里拆出); M1 加入
 * 配网窗口要用的四件事: 开/关热点、用一组凭据试连、成功后持久化、扫描周边热点。
 *
 * 职责: 初始化 esp_netif/wifi, 自动重连(指数退避), 通过事件总线上报状态:
 *   CUBE_EVT_WIFI_CONNECTED(payload: NULL) / CUBE_EVT_WIFI_DISCONNECTED(payload: int 原因码)
 *   / CUBE_EVT_TIME_SYNCED
 * 日志只打 SSID, 永远不打密码。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>
#include <esp_netif.h>

#ifdef __cplusplus
extern "C" {
#endif

/* STA 当前的链路信息(给屏幕显示用) */
typedef struct {
    char    ssid[33];       /* 已关联的热点名; 空串 = 没关联 */
    int8_t  rssi;           /* 信号强度 dBm; 127 = 未知 */
    char    ip[16];         /* 点分十进制; 空串 = 没有 */
} app_net_link_t;

/* 扫描到的热点(给配网页用; 字段是平台无关的, 加密方式用 wifi_authmode_t 的数值) */
typedef struct {
    char    ssid[33];       /* NUL 结尾; 原始字节(不保证是合法 UTF-8) */
    int8_t  rssi;           /* 信号强度 dBm */
    uint8_t auth;           /* wifi_authmode_t */
    uint8_t channel;
} app_net_ap_t;

/* 初始化 WiFi 栈并异步连接(不阻塞调用方)。
 * 返回值:
 *   ESP_OK            NVS 里有凭据, 已开始连接
 *   ESP_ERR_NOT_FOUND 没有凭据: WiFi 栈已起但不连接 —— 调用方进入配网(DESIGN.md §5.1)
 *   其他              WiFi 栈初始化失败(调用方降级为无网运行) */
esp_err_t app_net_start(void);

/* NVS 里是否已有 WiFi 凭据 */
bool app_net_has_credentials(void);

/* STA 是否已获 IP */
bool app_net_is_up(void);
esp_err_t app_net_wait_up(int timeout_ms);

/* WiFi 栈是否已就绪(app_net_start 完成; 配网窗口前置) */
bool app_net_ready(void);

/* STA 当前关联的热点/信号/IP(轻量, 可在定时器回调里调)。返回是否已取得 IP */
bool app_net_link_info(app_net_link_t *out);

/* 配网窗口配套: 抑制/恢复 STA 自动重连 —— 窗口期热点与网页服务接管射频状态机,
 * 我方 handler 不得抢连/排重连。app_net_ap_enable() 会自动打开它 */
void app_net_prov_guard(bool on);

/* ==================== 配网窗口(M1; app_prov_web 调用) ==================== */

/* 开热点(DESIGN.md §5.1: 设备开热点, 手机连上来填 WiFi)。会: 抑制 STA 自动重连 → 停 WiFi →
 * 切到"热点+STA"模式 → 配热点 → 重新启动 WiFi。阻塞约几百毫秒。
 *   ssid      1~32 字节; password NULL/空 = 开放热点, 否则 8~63 字节(WPA2)
 *   max_conn  最多允许几台设备连上来(建议 2~3)
 * 热点配置只留在内存, 不写 NVS。调用前须 app_net_start() 过 */
esp_err_t app_net_ap_enable(const char *ssid, const char *password, uint8_t max_conn);

/* 关热点: 停 WiFi → 回到纯 STA 模式 →(这次窗口里的试连没有提交: 把已保存的凭据换回驱动)→
 * 恢复自动重连 → 重新启动 WiFi(STA_START 事件触发自动连接, 连的是驱动里当前的配置)。
 * 注意会断开 STA 已有的连接(模式切换要求先停 WiFi) */
esp_err_t app_net_ap_disable(void);
bool app_net_ap_is_up(void);

/* 热点的网络接口句柄(配网的 HTTP 服务器只绑定在它上面); 热点没开 = NULL */
esp_netif_t *app_net_ap_netif(void);

/* 用一组凭据【试连一次】: 只写进驱动的内存配置, 不写 NVS; 之后看 CUBE_EVT_WIFI_CONNECTED
 * (成功)或 CUBE_EVT_WIFI_DISCONNECTED(失败, 原因码在 payload)。窗口期不自动重连, 所以一次
 * 试连只会出一个结果。ssid/password 只在本次调用期间使用, 不留副本、不入日志。
 * 上一次试连结束(提交)前再调, 返回 ESP_ERR_INVALID_STATE */
esp_err_t app_net_try_credentials(const char *ssid, const char *password);

/* 试连成功后调用: 把驱动当前的配置(热点名 + 密码)存进我们自己的 NVS 键, 写完读回核对,
 * 并结束这次试连。之后开机自动连。内部有 flash 写, 调用方任务的栈要在内部 RAM */
esp_err_t app_net_commit_credentials(void);

/* 放弃进行中的试连(试连靠超时判失败时调用: 驱动自己不会停, 不放弃的话下一次试连发不出去) */
void app_net_abort_try(void);

/* 忘掉已保存的 WiFi 凭据(重新配网 / 恢复出厂用): 从 NVS 删掉, 断开连接, 清掉驱动里的配置 */
esp_err_t app_net_forget_credentials(void);

/* 自检用: 把一组固定的假凭据(热点 esp-pod-test)存进 NVS, 会覆盖已存的 WiFi。用来验证
 * "存 → 重启 → 读回 → 交给驱动" 这条链: 存完重启, `net` 应显示有凭据; 验完用
 * app_net_forget_credentials() 清掉 */
esp_err_t app_net_save_dummy_credentials(void);

/* 扫描周边热点, 结果按信号强度降序、同名热点只留信号最强的一条。阻塞 2~4 秒。
 * 正在连接时不能扫(返回 ESP_ERR_WIFI_STATE)。返回写入的条数, 失败返回负的 esp_err_t。
 * 缓冲自己按 max 个 app_net_ap_t 准备 */
int app_net_scan(app_net_ap_t *out, int max);

#ifdef __cplusplus
}
#endif
