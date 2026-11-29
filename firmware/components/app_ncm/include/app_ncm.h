/*
 * app_ncm.h —— 网易云音乐客户端(L3 云服务协议库; 设备直连, DESIGN.md §5)
 *
 * 能力:
 *   - 歌单 / 歌曲 / 取播放地址(M3): 口径照 api-enhanced, 都要登录态; 见下方"歌单 / 歌曲 / 播放地址"。
 *     取播放地址用的是旧接口(esp-cube 真机验证过游客口径); 三个接口的真实返回形态见 ncm_resp.h。
 *   - 二维码登录三接口(M2): 取二维码 key / 查扫码状态 / 账号信息。2026-11-28 板上实测走通
 *     (默认发法 = 明文 api + 官方客户端请求样式, weapi 版被风控拒绝)。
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
#include "freertos/FreeRTOS.h"

#include "pod_events.h"      /* 事件号与事件类型(词汇表); 总线 API 见 cube_event_bus.h */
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

/* ==================== 歌单 / 歌曲 / 播放地址(M3; DESIGN.md §5.3 / §5.4) ====================
 * 三个接口都要登录态(cookie 罐)。发法照 api-enhanced 的口径, 看不懂回应就换另一种发法再试一次,
 * 之后记住成功的那个。全部同步阻塞, 只在栈不碰闪存的任务里调(ncm 任务 / 播放器任务)。 */

/* 取"喜欢的音乐"歌单: 用户歌单列表里 specialType == 5 的那个。响应大小看用户有几个歌单
 * (2026-11-28 板上实测 44 个歌单 91KB; limit 参数服务器不理) */
esp_err_t app_ncm_liked_playlist(const char *cookie, uint64_t uid, ncm_playlist_t *out);

/* "喜欢的歌曲"列表(响应只有几 KB, 但顺序和 App 里的歌单不一样 —— 2026-11-28 板上对比: 369 首里只有
 * 1 首位置相同), 只作歌单那条路不通时的兜底。*count = 写入的个数 */
esp_err_t app_ncm_liked_ids(const char *cookie, uint64_t uid, uint64_t *ids, size_t max, size_t *count);

/* 取歌单的全部歌曲 id(一次请求; 主路径, 顺序就是 App 里的顺序)。n=1 时响应里只有 id, 不带每首的
 * 详情(2026-11-28 板上实测: 369 首拿全, 64KB)。
 * *total 是歌单里的歌曲数; *total 大于 *count = 没拿全 */
esp_err_t app_ncm_playlist_song_ids(const char *cookie, uint64_t playlist_id, uint64_t *ids,
                                   size_t max, size_t *count, uint32_t *total);

/* 分批取歌曲详情(n 最多 1000): 名字、第一位歌手、时长、可播性提示 */
esp_err_t app_ncm_songs_detail(const char *cookie, const uint64_t *ids, size_t n,
                              ncm_song_info_t *out, size_t max, size_t *count, size_t *skipped);

/* 取一首歌的播放地址(DESIGN.md §5.4: 旧接口, 带登录态)。返回 ESP_OK = 问到了结论, 能不能播看
 * out->ok; ESP_ERR_* 是请求本身失败(网络)。地址已剥离 query */
esp_err_t app_ncm_song_url(uint64_t song_id, const char *cookie, ncm_song_url_t *out);

/* ==================== 歌单缓存 + ncm 任务(M3) ====================
 * ncm 任务(常驻, 栈在 PSRAM)是歌单数据的唯一主人: 登录成功后自动载入"喜欢的音乐"
 * (歌单列表 → 全部歌曲 id → 分批取详情: 第一批 25 首, 之后按这条路的实测下载速度取 150 / 50 / 25 首),
 * 结果放在 PSRAM 里给界面和播放器读;
 * 并应答播放器的取地址请求。状态变化经事件总线 CUBE_EVT_LIBRARY 发出。 */

/* 登录态的来源(main 负责接到 app_session 上 —— 本组件不反向依赖登录态组件) */
typedef struct {
    esp_err_t (*get_cookie)(char *buf, size_t cap);   /* app_session_cookie */
    uint64_t  (*get_uid)(void);                        /* app_session_uid */
    bool      (*logged_in)(void);                      /* app_session_logged_in */
} ncm_deps_t;

esp_err_t app_ncm_start(const ncm_deps_t *deps);   /* 创建 ncm 任务; 已登录则立即开始载入歌单 */
esp_err_t app_ncm_lib_reload(void);                /* 重新载入歌单 */
esp_err_t app_ncm_request_url(uint64_t song_id);  /* 请 ncm 任务去取一首歌的地址 */
void app_ncm_lib_mark_unplayable(size_t index);        /* 播放器试过: 这首播不了 → 界面置灰 */

/* 取地址的结果: err 是请求本身的结果(ESP_OK = 问到了结论); ok = 有可用的地址 */
typedef struct {
    uint64_t       song_id;
    esp_err_t      err;
    bool           ok;
    ncm_song_url_t url;
} ncm_url_result_t;
/* 等一个取地址的结果(wait 个 tick) */
bool app_ncm_url_result(ncm_url_result_t *out, TickType_t wait);

/* 只读快照(任意任务可调)。载入中(LOADING)count 是"已经拿到详情的首数", 取歌只对前面的序号有效;
 * NONE / ERROR 时 count 是 0、取歌返回 NULL。指针只在下一次载入开始之前有效: 载入一开始数组就换新,
 * 所以不要跨事件缓存它 */
cube_lib_state_t app_ncm_lib_state(void);
size_t app_ncm_lib_count(void);
const ncm_song_info_t *app_ncm_lib_song(size_t index);
/* 同上, 但是整首拷贝(给 LVGL 任务这类不能缓存指针的调用方); 拷贝期间数组不会被换掉 */
bool app_ncm_lib_song_copy(size_t index, ncm_song_info_t *out);
const ncm_playlist_t *app_ncm_lib_playlist(void);
const char *cube_lib_state_word(cube_lib_state_t st);
unsigned app_ncm_stack_high_water(void);                 /* ncm 任务的栈高水位(没动过 = 0xFFFFFFFF) */

/* 控制台排障: 往 ncm 任务丢一条命令并立刻返回(结果看日志)。cmd 用下面的值 */
enum {
    NCM_DEBUG_LOAD = 1,     /* 载入歌单 */
    NCM_DEBUG_UNLOAD = 2,   /* 丢掉歌单 */
    NCM_DEBUG_PROBE = 3,    /* 探测: arg = 0 全部 / 1 歌单列表 / 2 歌单详情(两种 n) / 3 歌曲详情 / 4 取址 / 5 喜欢列表 */
    NCM_DEBUG_FAKE = 4,     /* 往歌单里填 arg 首编造的歌(调界面用, 不用等网络; 下次真正载入会换掉) */
};
esp_err_t app_ncm_debug(int cmd, int64_t arg);

#ifdef __cplusplus
}
#endif
