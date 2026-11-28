/*
 * app_ncm.h —— 网易云音乐客户端(L3 云服务协议库; 设备直连, DESIGN.md §5)
 *
 * 能力:
 *   - 取歌曲播放地址(标准音质): esp-cube 已真机验证的游客口径, 登录态【待验证】(M3)。
 *   - 二维码登录三接口(M2): 取二维码 key / 查扫码状态 / 账号信息。2026-11-28 用电脑匿名
 *     直连验证过口径(tools/ncm_probe.py); 在板子上【待验证】, 扫码成功的响应形态要等用户扫码。
 *
 * 加密: weapi(AES-128-CBC×2 + RSA-1024 裸模幂), 接口口径与
 * NeteaseCloudMusicApiEnhanced/api-enhanced 一致。登录三接口另有明文 api 的备选路径
 * (Kconfig ESP_POD_NCM_LOGIN_PLAIN_API)。
 * 播放地址为 HTTP MP3 渐进流(防盗链追踪参数已剥离), 交给播放器消费。
 *
 * 全部接口为同步阻塞(HTTP ~1-3s), 不得在事件循环/LVGL/混音任务上下文调用。
 *
 * 凭据纪律(DESIGN.md §5.2/§6): 登录 cookie(一个"cookie 罐": 服务器下发的一组 cookie)由调用方
 * (登录态组件, 从 credstore 解密)在【发请求的那一瞬间】传入; 本组件不留任何 cookie 副本、不写日志
 * (日志里只有 cookie 的名字和值的长度)。响应的解析见 ncm_resp.h。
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

#define NCM_STR_LEN       64

/* 歌曲条目(歌单/歌曲详情解析用; 字段口径见 DESIGN.md §5.3) */
typedef struct {
    uint64_t id;                        /* 歌曲 id */
    char name[NCM_STR_LEN];             /* 歌名(UTF-8, 超长截断) */
    char artist[NCM_STR_LEN];           /* 第一位歌手 */
    int fee;                            /* 0=版权异常 1=VIP 4=需购买 8=免费可播 */
    int duration_ms;
} ncm_song_t;

/* 取播放地址(旧接口 /weapi/song/enhance/player/url, 游客=标准 128k MP3)。
 *   cookie: 登录 cookie 罐("名=值; 名=值"; 可 NULL = 游客态); 只在本次请求里使用
 *   out_url: 剥离 query 后的地址(防盗链对策), URL 有效期约 20 分钟, 现取现播
 *   out_br: 可空, 实际码率
 * 当前是 esp-cube 真机验证过的游客口径(br=128000); 登录态与 DESIGN.md §5 表里的
 * 参数(br=999000)在 M3 上板验证后再改。 */
esp_err_t app_ncm_get_url(uint64_t song_id, const char *cookie, char *out_url,
                          size_t out_len, int *out_br);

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

#ifdef __cplusplus
}
#endif
