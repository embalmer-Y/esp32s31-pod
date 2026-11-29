/*
 * ncm_http.h —— 网易云接口的 HTTP 传输(组件私有: 只在 app_ncm 内用; 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 管的是"一个接口请求怎么发出去、响应怎么收回来", 不管接口是什么:
 *   - 两个接口域名里选一个(建连快慢 + 最近一次大响应体的吞吐), 传输失败自动换另一个;
 *   - 两种发法: 明文 api(请求头照官方客户端的样式, 带设备 id 和客户端 cookie)/ weapi(请求体加密, 请求头照网页端);
 *   - 收集响应里的 Set-Cookie(登录成功那一次的响应带着登录 cookie);
 *   - 各阶段耗时日志(建连 / 写请求 / 等响应头 / 读响应体)。
 * 可以从登录态任务和 ncm 任务两个任务里调(两边的接口都走这里) —— 所以域名的选择状态有锁。
 *
 * 线程 / 栈: 同步阻塞(HTTP ~1~3 秒, 最长 NCM_LIB_TIMEOUT_MS)。设备 id 第一次用要从 NVS 读: 调用方先调
 * ncm_http_warmup()(在内部 RAM 栈的上下文里), 之后这里的调用方可以是 PSRAM 栈(ncm / 播放器任务)。
 *
 * 纪律: 日志不打 cookie 的值、不打二维码 key、不打带签名参数的地址; 响应头一览里只有名字和值的长度。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include "sdkconfig.h"      /* NCM_LOGIN_PLAIN 看 Kconfig */

#include "app_ncm.h"         /* ncm_transport_t */

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 发法与请求样式 ==================== */

/* 登录接口走哪条路(DESIGN.md §5.2; Kconfig ESP_POD_NCM_LOGIN_PLAIN_API)。
 * 2026-11-28 用户实测: weapi 版取码、轮询都通, 但扫码后服务器回 8821(风控: "需要行为验证码
 * 验证"), 连续两次; 公开 issue(YesPlayMusic #2493)记录了同样的现象, 并报告改走
 * "interface.music.163.com 的明文 api + type=3 + 官方客户端请求样式"后登录成功。
 * 所以默认改成明文 api; weapi 留作可切回的备选。没开它就没有"官方客户端的请求样式"可用 */
#if defined(CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API) && CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API
#define NCM_LOGIN_PLAIN 1
#else
#define NCM_LOGIN_PLAIN 0
#endif

#define NCM_UA          "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) " \
                        "AppleWebKit/537.36 (KHTML, like Gecko) " \
                        "Chrome/124.0.0.0 Safari/537.36 Edg/124.0.0.0"
/* 明文 api 路径的 UA: api-enhanced 的 'api' 分支默认用它(iPhone 客户端), 与下面那组
 * 桌面客户端的 cookie 一起发 —— 那是公开 issue 里唯一有登录成功记录的请求样式 */
#define NCM_UA_APP      "NeteaseMusic 9.0.90/5038 (iPhone; iOS 16.2; zh_CN)"
#define NCM_TIMEOUT_MS  12000
#define NCM_RESP_INIT   (8 * 1024)
#define NCM_RESP_MAX    (48 * 1024)     /* 响应体上限: 已登录时的账号信息约 2~3KB */
#define NCM_SET_COOKIE_MAX 12           /* 一条响应里最多认几条 Set-Cookie */
#define NCM_SUM_MAX     208            /* 响应头一览的长度(给日志看) */
#define NCM_COOKIE_HDR_MAX 1536         /* 客户端 cookie 那一整头的最大长度(含 cookie 罐) */

/* 响应里的 Set-Cookie(每条是头的值: "MUSIC_U=…; Max-Age=…; Path=/")。登录成功的那次
 * 响应带着登录 cookie, 所以用完必须 ncm_set_cookies_free(清零后释放) */
typedef struct {
    char *v[NCM_SET_COOKIE_MAX];
    int   n;
    char  sum[NCM_SUM_MAX];             /* 全部响应头的一览: 只有名字和值的长度 */
} ncm_set_cookies_t;

typedef struct {
    const char *cookie;                  /* 登录 cookie 罐("名=值; 名=值"); NULL / 空 = 游客态 */
    ncm_set_cookies_t *sc;               /* 响应头的收集处(清零过的); NULL = 不收集 */
    size_t resp_max;                     /* 响应体上限; 0 = NCM_RESP_MAX */
    int timeout_ms;                      /* 每次收发的超时; 0 = NCM_TIMEOUT_MS */
} ncm_req_t;

void ncm_set_cookies_free(ncm_set_cookies_t *sc);

/* 设备 id 第一次用要从 NVS 读: 在创建 PSRAM 栈的任务之前、内部 RAM 栈的上下文里调一次 */
void ncm_http_warmup(void);

/* ==================== 发请求 ==================== */

/* POST 一个接口, 返回 NUL 结尾的响应体(malloc, 调用方 free)。先走首选域名, 传输失败
 * (连不上 / 超时 / 响应没收全 / HTTP 非 200)就换另一个域名再来一次; 成功后记住。
 *   NCM_T_PLAIN  明文 api: body 是表单编码原样发, 请求头照官方客户端的样式
 *   NCM_T_WEAPI  weapi: body 是 JSON, 加密后发, 请求头照网页端的样式
 * (没开 NCM_LOGIN_PLAIN 时没有客户端样式可用, 一律按 weapi 发)
 * cookie 仅在函数内存活: 经 esp_http_client_set_header 拷进本次请求的头部, cleanup 后随句柄释放 */
esp_err_t ncm_post(const char *api_path, const char *body, ncm_transport_t t,
                   const ncm_req_t *req, char **out_resp);

/* 距上次探测域名超过一分钟就再探一次(载入歌单、取播放地址之前调) */
void ncm_host_pick_if_stale(void);

/* 当前首选域名最近一次大响应体的吞吐(KB/s); 没测过 = 0 */
int ncm_http_kbps(void);

/* 每次歌单请求之前调: 当前域名刚测出来是慢路, 另一个不是"刚测出来的慢路" → 换过去 */
void ncm_host_adapt(void);

#ifdef __cplusplus
}
#endif
