/*
 * app_prov_web.h —— 网页配网(L2; DESIGN.md §5.1)
 *
 * 没有 WiFi 凭据(或开机连不上)时, 设备开一个热点, 手机连上来用浏览器填 WiFi:
 *   GET  /               配网页(内嵌)
 *   GET  /api/scan       扫描周边热点 → [{ssid, rssi, sec, bars}, …](ssid 是净化过的显示名)
 *   GET  /api/status     {state, msg}: state = wait / phone / connecting / failed / success
 *   POST /api/creds      {ap: 序号, password} 或 {ssid: 名字, password} → {ok:true} 或 {ok:false, error}
 *
 * 流程: start() 开热点 + 起服务 → 手机提交 → 用提交的凭据【试连】(不写 NVS) → 连上才把凭据
 * 存进 NVS, 关热点, 回到 STA 自动连接; 失败则把原因告诉手机, 等它重试。
 * 状态经事件总线 CUBE_EVT_PROV 发给屏幕(在本组件的任务里派发, 订阅者回调须短小)。
 *
 * 凭据纪律: WiFi 密码只在处理 POST 的那一瞬间存在(请求缓冲 → 交给 WiFi 驱动), 不留副本、
 * 不入日志、不进事件。热点自身的密码显示在屏幕上(一次性、随机的), 不算秘密。
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];        /* 热点名, 如 "esp-pod-7F3A" */
    char password[64];    /* 热点密码(8 位数字) */
} app_prov_web_ap_t;

/* 开配网窗口(幂等; 已开着返回 ESP_OK)。会: 生成热点名/随机密码 → 开热点(阻塞几百毫秒)→
 * 起只绑定在热点接口上的 HTTP 服务 → 建配网任务。须先 app_net_start()。
 *   idle_timeout  true = 长时间没人来就自动关窗(用于"开机连不上"的情形: NVS 里还有能用的
 *                  凭据可退); false = 一直开到配成功(用于首次配网: 没有退路) */
esp_err_t app_prov_web_start(bool idle_timeout);

/* 请求关窗(异步, 由配网任务执行; 立即返回)。没开着返回 ESP_ERR_INVALID_STATE */
esp_err_t app_prov_web_stop(void);

bool app_prov_web_active(void);

/* 热点名与密码(给屏幕显示); 没开着返回 false */
bool app_prov_web_ap_info(app_prov_web_ap_t *out);

/* 配网页地址(屏幕上的二维码内容) */
const char *app_prov_web_url(void);

/* 窗口当前状态的短词(wait / phone / connecting / failed / success / stopped), CLI 显示用 */
const char *app_prov_web_state_word(void);

#ifdef __cplusplus
}
#endif
