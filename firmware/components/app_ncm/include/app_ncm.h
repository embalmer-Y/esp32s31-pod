/*
 * app_ncm.h —— 网易云音乐客户端(L3 云服务协议库; 设备直连, DESIGN.md §5)
 *
 * 能力:
 *   - 二维码登录三接口(M2): 取二维码 key / 查扫码状态 / 账号信息。2026-11-28 板上实测走通
 *     (默认发法 = 明文 api + 官方客户端请求样式, weapi 版被风控拒绝)。**这个头只有这些** —— 给登录态组件用。
 *   - 歌单 / 歌曲 / 取播放地址(M3) 和常驻的 ncm 任务: ncm_library.h —— 给播放器和装配层用。
 *
 * 内部的分工(2026-11-29 架构重构批次 C; 原来都在一个 1630 行的 app_ncm.c 里):
 *   ncm_http.c        HTTP 传输: 两个接口域名里选、明文 / weapi 两种发法、官方客户端的请求样式、收 Set-Cookie
 *   ncm_login_api.c   登录三接口
 *   ncm_lib_api.c     歌单的五个接口(组件私有: 组件外没有人直接调)
 *   ncm_library.c     歌单缓存 + ncm 任务 + 应答取地址
 *   ncm_probe.c       控制台的探测命令(纯调试)
 *   ncm_resp.c        响应解析与请求侧的小规则(纯 C, 宿主可测)
 *   ncm_weapi.c       weapi 加密(AES-128-CBC×2 + RSA-1024 裸模幂; api-enhanced 的 weapi() 的 C 移植)
 *
 * 全部接口为同步阻塞(HTTP ~1-3s), 不得在事件循环/LVGL/混音任务上下文调用。
 * 接口口径与 NeteaseCloudMusicApiEnhanced/api-enhanced 一致(社区逆向路径, 不是官方接口)。
 *
 * 凭据纪律(DESIGN.md §5.2/§6): 登录 cookie(一个"cookie 罐": 服务器下发的一组 cookie)由调用方
 * (登录态组件, 从 credstore 解密)在【发请求的那一瞬间】传入; 本组件不留任何 cookie 副本、不写日志
 * (日志里只有 cookie 的名字和值的长度)。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#include "ncm_resp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 二维码登录(M2; DESIGN.md §5.2) ==================== */


/* 取二维码 key。成功时 out_key 是 NUL 结尾的 key(可见 ASCII, 实测 36 字符); 二维码的
 * 内容 = NCM_LOGIN_QR_URL + key。cap 建议 NCM_UNIKEY_MAX */
esp_err_t app_ncm_qr_unikey(char *out_key, size_t cap);

/* 查一次扫码状态。成功(HTTP 通、响应可解析)返回 ESP_OK, 结果在 *out_code:
 *   NCM_QR_WAIT_SCAN / NCM_QR_SCANNED / NCM_QR_EXPIRED / NCM_QR_VERIFY(被风控拒绝, 说明见日志)
 *   / NCM_QR_OTHER(原码见日志)
 *   NCM_QR_AUTHED: 授权成功, out_cookie 里是服务器下发的一组 cookie 收成的"cookie 罐"
 *                 ("名=值; 名=值; …", cap 建议 NCM_COOKIE_MAX)。实测(2026-11-28)新流程下发的是
 *                 MUSIC_R_U 等 12 个, 不一定有 MUSIC_U —— 罐里是什么要看日志, 能不能当登录态
 *                 用要靠 app_ncm_account() 向服务器确认, 不行先试 app_ncm_login_refresh()。
 *                 out_cookie 为空串 = 一个 cookie 都没收到, 调用方按失败处理 */
esp_err_t app_ncm_qr_poll(const char *key, ncm_qr_code_t *out_code, char *out_cookie,
                          size_t cap);

/* 两种发法(2026-11-28 实测: 明文 api + 客户端样式过了风控, weapi 被 8821 拒; 但扫码之后
 * 的"登录刷新 / 账号信息"哪种发法管用还没定, 所以都留着) */
typedef enum {
    NCM_T_PLAIN = 0,            /* 明文 api + 官方客户端请求样式 */
    NCM_T_WEAPI = 1,            /* weapi 加密 + 网页端请求样式 */
} ncm_transport_t;

/* 账号信息: 确认 cookie 是否有效, 顺便取昵称和 uid。cookie = cookie 罐(NULL / 空 = 游客态)。
 * out->code 是响应里的 code(未登录时 301 或负数; 实测未登录时也可能是 200 + account 为空) */
esp_err_t app_ncm_account(const char *cookie, ncm_account_resp_t *out);
esp_err_t app_ncm_account_t(const char *cookie, ncm_transport_t t, ncm_account_resp_t *out);

/* 登录刷新(api-enhanced 的 login_refresh: /api/login/token/refresh): 带着扫码得到的 cookie 罐
 * 去问一次, 服务器新下发的 cookie 合并进罐(同名覆盖)。返回 ESP_OK = 接口回 code 200。
 * 无论成败罐都可能已被更新, 调用方接着用 app_ncm_account() 确认 */
esp_err_t app_ncm_login_refresh(char *cookie, size_t cap);
esp_err_t app_ncm_login_refresh_t(char *cookie, size_t cap, ncm_transport_t t);

/* 登录接口此刻走哪条路: "weapi" / "plain-api"(给控制台和日志看) */
const char *app_ncm_login_transport(void);

/* 歌单、歌曲、取播放地址和常驻的 ncm 任务在 ncm_library.h(2026-11-29 架构重构: 这个头原来把两类
 * 使用方的接口混在一起 —— 登录态组件只要登录接口, 播放器和装配层只要歌单服务) */

#ifdef __cplusplus
}
#endif
