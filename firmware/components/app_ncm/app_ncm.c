/*
 * app_ncm.c —— 网易云音乐客户端实现(登录三接口 + 歌单 / 歌曲 / 取播放地址 + 歌单缓存与 ncm 任务)
 *
 * 搬自 esp-cube 工作区 app_ncm/app_ncm.c(2026-11-28): 去掉搜索(DESIGN.md §1.2 首版不做);
 * cookie 由常驻静态缓冲改为逐次传参(本组件不再持有登录凭据)。M2 加入登录三接口,
 * M3 加入歌单接口和歌单缓存任务; 响应的解析在 ncm_resp.c(纯 C, 宿主可测)。
 * (2026-11-29 注: 这个文件现在装着五类职责 —— HTTP 传输与域名选择、设备 id、登录接口、歌单接口、
 * 歌单缓存任务、调试探测 —— 架构重构的批次 C 把它拆开, 见 docs/开发台账.md 批次"架构重构"。)
 *
 * HTTP 口径:
 *   POST https://interface.music.163.com/<weapi 或明文 api>/<api>
 *   表单 = weapi(json) 或明文 json; 头 = UA + Referer; 登录后的请求带 cookie 罐。
 *   - 取播放地址: 2026-11-28 在 Pod 上带登录态实测(明文 api, br=320000 → MP3)。
 *     播放地址剥离 query(vuutv 为网页端校验参数, 非 app 客户端携带会被 CDN 403)。
 *   - 登录三接口(unikey / client/login / account/get): 2026-11-28 先用电脑匿名直连验证
 *     (tools/ncm_probe.py), 同日在板子上实测走通(用户扫码; 明文 api 版, weapi 版被风控拒绝;
 *     DESIGN.md §5.2)。
 *
 * 纪律: 日志不打 cookie、不打二维码 key(扫过码之前它等于一张还没签名的登录票)、
 * 不打带签名参数的播放地址。
 */
#include "app_ncm.h"
#include "ncm_weapi.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"    /* xTaskCreatePinnedToCoreWithCaps(PSRAM 栈) */
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/netdb.h"             /* 域名快慢探测 */
#include "lwip/sockets.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include "cubecore.h"
#include "pod_events.h"
#include "app_kv.h"
#include "cJSON.h"

static const char *TAG = "ncm";

/* 接口域名(两个都答同样的接口; cookie 的域是 .music.163.com, 两边通用)。
 * 首选 interface(官方客户端的接口域名); 传输失败(连不上 / 超时 / 响应没收全)就换另一个, 成功后记住。
 * 2026-11-28 板上实测: interface 解析到 111.124.200.67 时 TCP 建连要 2.3 秒、响应体只有几 KB/s
 * (91KB 读 12~36 秒, 64KB 读了 43 秒没读完), 同一时刻 music.163.com 建连 16 毫秒、151KB 用 1.4 秒;
 * 更早一次 interface 也是快的 —— 是那个节点的路径时好时坏, 不是设备的问题 */
#define NCM_HOST_PRIMARY "interface.music.163.com"
#define NCM_HOST_BACKUP  "music.163.com"
#define NCM_HOSTS_N      2
static const char *const ncm_hosts[NCM_HOSTS_N] = { NCM_HOST_PRIMARY, NCM_HOST_BACKUP };
static int s_host_pref = 0;                 /* 当前首选(两个任务都可能改: 都只写 0 / 1, 抢着写无害) */
#define NCM_HOST_SLOW_MS   1000             /* 建连超过这个算慢路 */
#define NCM_HOST_PROBE_S   3                /* 探测的上限秒数 */
#define NCM_HOST_REPICK_MS 60000            /* 多久重新探一次 */

/* 域名快慢探测: 解析 + 非阻塞 connect + select(上限 3 秒)。返回建连毫秒数, 失败 = -1。
 * 只建 TCP 连接, 不发任何数据 */
static int host_connect_ms(const char *host)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int ms = -1;
    if (fd >= 0) {
        fcntl(fd, F_SETFL, O_NONBLOCK);
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(443) };
        memcpy(&sa.sin_addr, &((const struct sockaddr_in *)res->ai_addr)->sin_addr, sizeof(sa.sin_addr));
        int64_t t0 = esp_timer_get_time();
        int c = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        if (c == 0) {
            ms = 0;
        } else if (errno == EINPROGRESS) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(fd, &wf);
            struct timeval tv = { .tv_sec = NCM_HOST_PROBE_S, .tv_usec = 0 };
            int soerr = -1;
            socklen_t sl = sizeof(soerr);
            if (select(fd + 1, NULL, &wf, NULL, &tv) > 0 &&
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                ms = (int)((esp_timer_get_time() - t0) / 1000);
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    return ms;
}

/* 选首选域名: 首选不慢就不动它; 首选连不上、或者它慢而另一个明显快(不到它的 1/4)就用另一个 */
static void host_pick(void)
{
    int a = host_connect_ms(ncm_hosts[0]);
    int b = host_connect_ms(ncm_hosts[1]);
    int pick = 0;
    if (a < 0) {
        pick = (b >= 0) ? 1 : 0;
    } else if (a > NCM_HOST_SLOW_MS && b >= 0 && b * 4 < a) {
        pick = 1;
    }
    ESP_LOGI(TAG, "hosts: %s %d ms, %s %d ms -> %s", ncm_hosts[0], a, ncm_hosts[1], b, ncm_hosts[pick]);
    s_host_pref = pick;
}

static int64_t s_host_pick_at;              /* 上次探测的时刻(esp_timer 微秒) */

/* 建连快不等于下载快(板上实测: 建连 63 毫秒, 64KB 的响应体读了 28 秒), 所以每个域名再记一笔
 * "最近一次大响应体的吞吐", 每次歌单请求之前按它调整首选 */
typedef struct { int64_t at_us; int kbps; } host_stat_t;
static host_stat_t s_host_stat[NCM_HOSTS_N];
#define NCM_HOST_STAT_TTL_US (5 * 60 * 1000000LL)   /* 吞吐记录多久过期(路径时好时坏) */
#define NCM_HOST_SLOW_KBPS   20       /* 低于它算慢路(好的时候实测 150~300 KB/s, 坏的时候 1.5~8 KB/s) */

static void host_note(int idx, int64_t t_body_start, size_t got)
{
    if (idx < 0 || idx >= NCM_HOSTS_N || got < 8192) return;    /* 小响应体测不出吞吐 */
    int64_t ms = (esp_timer_get_time() - t_body_start) / 1000;
    s_host_stat[idx].at_us = esp_timer_get_time();
    s_host_stat[idx].kbps = (int)((uint64_t)got * 1000 / 1024 / (unsigned)(ms > 0 ? ms : 1));
}

static bool host_is_slow(int idx)
{
    return s_host_stat[idx].at_us != 0 &&
           esp_timer_get_time() - s_host_stat[idx].at_us < NCM_HOST_STAT_TTL_US &&
           s_host_stat[idx].kbps < NCM_HOST_SLOW_KBPS;
}

static void host_stat_clear(void)
{
    memset(s_host_stat, 0, sizeof(s_host_stat));
}

/* 每次歌单请求之前调: 当前域名刚测出来是慢路, 另一个不是"刚测出来的慢路"(没测过, 或者是快的) → 换过去 */
static void host_adapt(void)
{
    int cur = s_host_pref, other = (cur + 1) % NCM_HOSTS_N;
    if (host_is_slow(cur) && !host_is_slow(other)) {
        ESP_LOGW(TAG, "hosts: %s is slow (%d KB/s) -> try %s", ncm_hosts[cur], s_host_stat[cur].kbps,
                 ncm_hosts[other]);
        s_host_pref = other;
    }
}

/* 距上次探测超过 NCM_HOST_REPICK_MS 就再探一次(载入歌单、取播放地址之前调) */
static void host_pick_if_stale(void)
{
    int64_t now = esp_timer_get_time();
    if (s_host_pick_at == 0 || now - s_host_pick_at > (int64_t)NCM_HOST_REPICK_MS * 1000) {
        s_host_pick_at = now;
        host_pick();
    }
}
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

/* 登录三接口走哪条路(DESIGN.md §5.2; 见 Kconfig)。
 * 2026-11-28 用户实测: weapi 版取码、轮询都通, 但扫码后服务器回 8821(风控: "需要行为验证码
 * 验证"), 连续两次; 公开 issue(YesPlayMusic #2493)记录了同样的现象, 并报告改走
 * "interface.music.163.com 的明文 api + type=3 + 官方客户端请求样式"后登录成功。
 * 所以默认改成明文 api; weapi 留作可切回的备选 */
#if defined(CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API) && CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API
#define NCM_LOGIN_PLAIN   1
#define NCM_PATH_UNIKEY   "/api/login/qrcode/unikey"
#define NCM_PATH_QR_POLL  "/api/login/qrcode/client/login"
#define NCM_PATH_ACCOUNT  "/api/nuser/account/get"
#define NCM_PATH_REFRESH  "/api/login/token/refresh"
/* 备用的 weapi 发法(登录刷新、账号信息: 明文那种不行时再试这种) */
#define NCM_PATH_ACCOUNT_W "/weapi/w/nuser/account/get"
#define NCM_PATH_REFRESH_W "/weapi/login/token/refresh"
#else
#define NCM_LOGIN_PLAIN   0
#define NCM_PATH_UNIKEY   "/weapi/login/qrcode/unikey"
#define NCM_PATH_QR_POLL  "/weapi/login/qrcode/client/login"
#define NCM_PATH_ACCOUNT  "/weapi/w/nuser/account/get"
#define NCM_PATH_REFRESH  "/weapi/login/token/refresh"
#define NCM_PATH_ACCOUNT_W NCM_PATH_ACCOUNT
#define NCM_PATH_REFRESH_W NCM_PATH_REFRESH
#endif

/* ==================== 官方客户端的请求样式(明文 api 路径用) ==================== */

#if NCM_LOGIN_PLAIN
#define DEV_ID_NVS_KEY  "ncm_device_id" /* 命名空间是 app_kv 的 APP_KV_NS(与 WiFi 凭据、音量亮度共用) */

#define DEV_ID_CHARS     52              /* api-enhanced 的 generateDeviceId(): 52 个大写十六进制字符 */
static char s_device_id[DEV_ID_CHARS + 1];  /* 首次用时随机生成并存进 NVS */

static void rand_hex(char *out, size_t chars)
{
    static const char dig[] = "0123456789ABCDEF";
    for (size_t i = 0; i < chars; i++) {
        out[i] = dig[esp_random() & 15];
    }
    out[chars] = 0;
}

/* 设备 id: 官方客户端装好后一直不变, 我们也第一次生成后存起来(不做就是每次开机一台"新设备")。
 *
 * 2026-11-29 修复(架构重构批次 B, 板上证实的缺陷): 这段原来是
 *     size_t len = sizeof(s_device_id) - 1;  nvs_get_str(h, key, s_device_id, &len);
 *     if (err == ESP_OK && len == DEV_ID_CHARS) …
 * nvs_get_str 的长度含结尾的 0(乐鑫头文件写明), 52 个字符的 id 要 53 字节: 容量给少了 → 每次
 * ESP_ERR_NVS_INVALID_LENGTH → 走"重新生成"的分支 —— 也就是从 M2 起每次开机都在换设备 id。
 * 现在容量给整个缓冲、按字符串长度判断。 */
static const char *device_id(void)
{
    if (s_device_id[0] != 0) return s_device_id;
    esp_err_t err = app_kv_get_str(APP_KV_NS, DEV_ID_NVS_KEY, s_device_id, sizeof(s_device_id));
    if (err == ESP_OK && strlen(s_device_id) == DEV_ID_CHARS) return s_device_id;   /* 存过: 沿用 */
    rand_hex(s_device_id, DEV_ID_CHARS);
    (void)app_kv_set_str(APP_KV_NS, DEV_ID_NVS_KEY, s_device_id);   /* 存不了: 这次开机先凑合, 下次再存 */
    return s_device_id;
}

/* 官方客户端的 Cookie 头(照 api-enhanced 明文 api 分支的 createHeaderCookie):
 *   osver / deviceId / os=pc / appver / versioncode / mobilename / buildver / resolution /
 *   __csrf / channel / requestId, 登录后再接上 cookie 罐("名=值; 名=值; …") —— 服务器下发过的
 *   cookie, 像浏览器一样原样带回(罐里的值在收进来时已经查过: 没有控制字符、空白、分号) */
static void client_cookie(char *out, size_t cap, const char *jar)
{
    /* __csrf 取罐里的(登录后服务器会给); 罐里没有就留空 */
    char csrf[64] = "";
    if (jar != NULL) {
        char v[64];
        if (ncm_resp_cookie_jar_get(jar, "__csrf", v, sizeof(v))) {
            bool hex = v[0] != 0;
            for (const char *q = v; *q; q++) {
                if (!((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') || (*q >= 'A' && *q <= 'F'))) hex = false;
            }
            if (hex) snprintf(csrf, sizeof(csrf), "%s", v);
        }
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    int w = snprintf(out, cap,
                     "osver=Microsoft-Windows-10-Professional-build-19045-64bit; deviceId=%s; os=pc; "
                     "appver=3.1.17.204416; versioncode=140; mobilename=; buildver=%lld; "
                     "resolution=1920x1080; __csrf=%s; channel=netease; requestId=%lld_%04u",
                     device_id(), (long long)time(NULL), csrf, (long long)now_ms,
                     (unsigned)(esp_random() % 10000u));
    if (w < 0 || (size_t)w >= cap) {
        out[0] = 0;                           /* 放不下(不该发生): 宁可不带这一头, 不发半截 */
        return;
    }
    if (jar != NULL && jar[0] != 0) {
        size_t used = (size_t)w;
        int w2 = snprintf(out + used, cap - used, "; %s", jar);
        if (w2 < 0 || (size_t)w2 >= cap - used) out[used] = 0;   /* 放不下就不带登录 cookie */
    }
}
#endif /* NCM_LOGIN_PLAIN */

/* 响应里的 Set-Cookie(每条是头的值: "MUSIC_U=…; Max-Age=…; Path=/")。登录成功的那次
 * 响应带着登录 cookie, 所以释放前清零。sum 是全部响应头的一览, 只有名字和值的长度 */
typedef struct {
    char *v[NCM_SET_COOKIE_MAX];
    int   n;
    char  sum[NCM_SUM_MAX];
} ncm_set_cookies_t;

typedef struct {
    const char *cookie;                  /* 登录 cookie 罐("名=值; 名=值"); NULL / 空 = 游客态 */
    ncm_set_cookies_t *sc;               /* 响应头的收集处(清零过的); NULL = 不收集 */
    size_t resp_max;                     /* 响应体上限; 0 = NCM_RESP_MAX */
    int timeout_ms;                      /* 每次收发的超时; 0 = NCM_TIMEOUT_MS */
} ncm_req_t;

static void set_cookies_free(ncm_set_cookies_t *sc)
{
    for (int i = 0; i < sc->n; i++) {
        cube_wipe(sc->v[i], strlen(sc->v[i]));
        free(sc->v[i]);
    }
    sc->n = 0;
}

/* 每条响应头都会经过这里(在发请求的任务上下文里)。头的值只在这次事件期间有效。
 * 一览里只记名字和值的长度 —— 值里可能有登录 cookie, 不能进日志 */
static esp_err_t http_evt_cb(esp_http_client_event_t *e)
{
    if (e->event_id != HTTP_EVENT_ON_HEADER || e->user_data == NULL) return ESP_OK;
    ncm_set_cookies_t *sc = e->user_data;
    if (e->header_key == NULL || e->header_value == NULL) return ESP_OK;
    size_t len = strlen(e->header_value);
    size_t used = strlen(sc->sum);
    int w = snprintf(sc->sum + used, sizeof(sc->sum) - used, "%.32s(%u) ", e->header_key,
                     (unsigned)len);
    if (w < 0 || (size_t)w >= sizeof(sc->sum) - used) sc->sum[used] = 0;   /* 放不下就不记这一条 */
    if (strcasecmp(e->header_key, "Set-Cookie") != 0) return ESP_OK;
    if (sc->n >= NCM_SET_COOKIE_MAX) return ESP_OK;
    if (len == 0 || len > 2048) return ESP_OK;        /* 异常长的头不要 */
    char *copy = malloc(len + 1);
    if (copy == NULL) return ESP_OK;
    memcpy(copy, e->header_value, len + 1);
    sc->v[sc->n++] = copy;
    return ESP_OK;
}

/* POST 一个接口, 返回 NUL 结尾的响应体(malloc, 调用方 free)。HTTP 状态不是 200 按
 * ESP_ERR_INVALID_RESPONSE 处理。cookie 仅在此函数内存活: 经 esp_http_client_set_header
 * 拷进本次请求的头部, cleanup 后随句柄释放。
 *   NCM_T_PLAIN  明文 api: body 是表单编码原样发, 请求头照官方客户端的样式
 *   NCM_T_WEAPI  weapi: body 是 JSON, 加密后发, 请求头照网页端的样式
 * (没开 NCM_LOGIN_PLAIN 时没有客户端样式可用, 一律按 weapi 发) */
static esp_err_t ncm_post_once(int hidx, const char *host, const char *api_path, const char *body,
                               ncm_transport_t t, const ncm_req_t *req, char **out_resp)
{
    const bool client = (t == NCM_T_PLAIN) && NCM_LOGIN_PLAIN;
    const size_t resp_max = (req->resp_max != 0) ? req->resp_max : NCM_RESP_MAX;
    const int timeout_ms = (req->timeout_ms > 0) ? req->timeout_ms : NCM_TIMEOUT_MS;
    int64_t t0 = esp_timer_get_time();
    char *enc = NULL;
    const char *payload = body;
    size_t payload_len = strlen(body);
    if (!client) {
        esp_err_t err = ncm_weapi_build(body, &enc, &payload_len);
        if (err != ESP_OK) {
            return err;
        }
        payload = enc;
    }

    char url[128];
    snprintf(url, sizeof(url), "https://%s%s", host, api_path);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,             /* 请求头里有一整条客户端 cookie(一千多字节) */
        .event_handler = http_evt_cb,
        .user_data = req->sc,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (http == NULL) {
        free(enc);
        return ESP_FAIL;
    }
    /* 客户端 cookie 那一头有一千多字节, 放堆上(不在调用任务的栈上); 用完清零再释放 */
    char *cookie = client ? calloc(1, NCM_COOKIE_HDR_MAX) : NULL;
    if (client && cookie == NULL) {
        free(enc);
        esp_http_client_cleanup(http);
        return ESP_ERR_NO_MEM;
    }
    if (client) {
        /* 明文 api: 照官方客户端的请求样式(见 client_cookie 的说明) */
        esp_http_client_set_header(http, "Content-Type",
                                   "application/x-www-form-urlencoded;charset=utf-8");
        esp_http_client_set_header(http, "User-Agent", NCM_UA_APP);
#if NCM_LOGIN_PLAIN
        client_cookie(cookie, NCM_COOKIE_HDR_MAX, req->cookie);
        if (cookie[0] != 0) esp_http_client_set_header(http, "Cookie", cookie);
#endif
    } else {
        /* weapi: 网页端的样式(esp-cube 真机验证过的口径) */
        esp_http_client_set_header(http, "Content-Type",
                                   "application/x-www-form-urlencoded");
        esp_http_client_set_header(http, "User-Agent", NCM_UA);
        esp_http_client_set_header(http, "Referer", "music.163.com");
        if (req->cookie != NULL && req->cookie[0] != 0) {
            esp_http_client_set_header(http, "Cookie", req->cookie);
        }
    }

    int64_t t_open = 0, t_write = 0, t_hdr = 0;
    esp_err_t err = esp_http_client_open(http, payload_len);
    t_open = esp_timer_get_time();
    if (cookie != NULL) {
        cube_wipe(cookie, strlen(cookie));
        free(cookie);
    }
    if (err == ESP_OK) {
        int w = esp_http_client_write(http, payload, (int)payload_len);
        if (w < 0) {
            err = ESP_FAIL;
        }
    }
    t_write = esp_timer_get_time();
    free(enc);
    enc = NULL;

    char *resp = NULL;
    size_t got = 0;
    int status = 0;
    int64_t clen = -1;
    if (err == ESP_OK) {
        clen = esp_http_client_fetch_headers(http);
        t_hdr = esp_timer_get_time();
        status = esp_http_client_get_status_code(http);
        if (clen + 1 > (int64_t)resp_max) {
            err = ESP_ERR_INVALID_SIZE;               /* 响应体大得不对劲 */
        } else {
            /* -1=chunked: 按块读到 EOF */
            bool truncated = false;
            size_t cap = clen > 0 ? (size_t)clen + 1 : NCM_RESP_INIT;
            resp = malloc(cap);
            if (resp != NULL) {
                while (got < cap - 1) {
                    int n = esp_http_client_read(http, resp + got, (int)(cap - 1 - got));
                    if (n <= 0) break;
                    got += (size_t)n;
                    if (got == cap - 1 && clen < 0) {   /* chunked 扩容 */
                        if (cap >= resp_max) {
                            truncated = true;           /* 撞上上限: 响应比预留的大 */
                            break;
                        }
                        size_t ncap = cap * 2 > resp_max ? resp_max : cap * 2;
                        char *nb = realloc(resp, ncap);
                        if (nb == NULL) break;
                        resp = nb;
                        cap = ncap;
                    }
                }
                resp[got] = 0;
                /* 读到一半断了(超时 / 断线): esp_http_client_read 回 0 或负数, 这里只有半截响应。
                 * 2026-11-28 板上实测: 歌单详情 n=100000 的响应读了几 MB 后停住, 半截 JSON 交给
                 * 解析器只会得到"看不懂", 还会被当成"换一种发法再试"—— 必须按传输失败处理 */
                /* (网易云的响应不是带 Content-Length 就是 chunked; 两种这里都判得出来) */
                if (clen >= 0) {
                    truncated = (got < (size_t)clen);
                } else {
                    truncated = !esp_http_client_is_complete_data_received(http);
                }
            }
            if (resp == NULL) {
                err = ESP_ERR_NO_MEM;
            } else if (got == 0) {
                err = ESP_FAIL;
            } else if (truncated) {
                if (clen >= 0) {
                    ESP_LOGE(TAG, "POST %s: incomplete response: %u of %lld bytes", api_path, (unsigned)got,
                             (long long)clen);
                } else {
                    ESP_LOGE(TAG, "POST %s: incomplete response: %u bytes, chunks not finished", api_path,
                             (unsigned)got);
                }
                err = ESP_ERR_INVALID_STATE;
            }
        }
    }
    esp_http_client_cleanup(http);

    /* 各阶段耗时: 建连(DNS + TCP + TLS) / 写请求 / 等响应头 / 读响应体。
     * 2026-11-28 板上排查"请求时快时慢"时加的 —— 只看总耗时分不清是网络慢还是服务器慢 */
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    char ph[96];
    snprintf(ph, sizeof(ph), "open %d, write %d, headers %d, body %d ms",
             (int)((t_open - t0) / 1000), (int)((t_write - t_open) / 1000),
             (int)((t_hdr - t_write) / 1000), (int)((esp_timer_get_time() - t_hdr) / 1000));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "POST %s%s failed: %s (%d ms; %s)", host, api_path, esp_err_to_name(err), ms, ph);
        free(resp);
        return err;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "POST %s%s: http %d (%u bytes, %d ms; %s)", host, api_path, status, (unsigned)got, ms, ph);
        if (req->sc != NULL) ESP_LOGW(TAG, "  headers: %s", req->sc->sum);
        free(resp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "POST %s%s: %u bytes, %d ms (%s)", host, api_path, (unsigned)got, ms, ph);
    if (req->sc != NULL) ESP_LOGI(TAG, "  headers: %s", req->sc->sum);
    host_note(hidx, t_hdr, got);
    *out_resp = resp;
    return ESP_OK;
}

/* 发一个接口请求: 先走首选域名, 传输失败(见 ncm_post_once 的 ESP_ERR_*; HTTP 非 200 也算)就换
 * 另一个域名再来一次。两条路都不通时回到首选, 下次还从它开始 */
static esp_err_t ncm_post(const char *api_path, const char *body, ncm_transport_t t,
                          const ncm_req_t *req, char **out_resp)
{
    int first = s_host_pref;
    esp_err_t err = ncm_post_once(first, ncm_hosts[first], api_path, body, t, req, out_resp);
    if (err == ESP_OK) return ESP_OK;
    int second = (first + 1) % NCM_HOSTS_N;
    esp_err_t err2 = ncm_post_once(second, ncm_hosts[second], api_path, body, t, req, out_resp);
    if (err2 == ESP_OK) {
        ESP_LOGW(TAG, "host %s unusable (%s); switching to %s", ncm_hosts[first], esp_err_to_name(err),
                 ncm_hosts[second]);
        s_host_pref = second;
        return ESP_OK;
    }
    /* 两条都不通: 回到首选, 吞吐记录也清掉(下次两边都算"没测过") */
    s_host_pref = 0;
    host_stat_clear();
    return err2;
}

/* 表单编码(明文 api 用): 未保留字符原样, 其余 %XX。key 已经限定为可见 ASCII */
static void url_encode(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (; *src && o + 4 < cap; src++) {
        unsigned char ch = (unsigned char)*src;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            dst[o++] = (char)ch;
        } else {
            o += (size_t)snprintf(dst + o, 4, "%%%02X", ch);
        }
    }
    dst[o] = 0;
}

/* 查扫码状态的请求体(JSON): key 交给 cJSON 做字符串转义 */
static char *qr_poll_body(const char *key)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return NULL;
    cJSON_AddStringToObject(root, "key", key);
    cJSON_AddNumberToObject(root, "type", 3);
    cJSON_AddStringToObject(root, "csrf_token", "");
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

esp_err_t app_ncm_qr_unikey(char *out_key, size_t cap)
{
    if (out_key == NULL || cap < 8) return ESP_ERR_INVALID_ARG;
    out_key[0] = 0;
    ncm_set_cookies_t sc = {0};
    ncm_req_t req = { .sc = &sc };
    char *resp = NULL;
    esp_err_t err = ncm_post(NCM_PATH_UNIKEY,
                             NCM_LOGIN_PLAIN ? "type=3" : "{\"type\":3,\"csrf_token\":\"\"}",
                             NCM_LOGIN_PLAIN ? NCM_T_PLAIN : NCM_T_WEAPI, &req, &resp);
    set_cookies_free(&sc);
    if (err != ESP_OK) {
        return err;
    }
    int rc = ncm_resp_unikey(resp, out_key, cap);
    free(resp);
    if (rc != 0) {
        ESP_LOGW(TAG, "unikey: response has no usable key");   /* 响应体里有 key, 不打印 */
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t app_ncm_qr_poll(const char *key, ncm_qr_code_t *out_code, char *out_cookie,
                          size_t cap)
{
    if (key == NULL || key[0] == 0 || out_code == NULL) return ESP_ERR_INVALID_ARG;
    *out_code = NCM_QR_OTHER;
    if (out_cookie != NULL && cap > 0) out_cookie[0] = 0;

    ncm_set_cookies_t sc = {0};
    ncm_req_t req = { .cookie = NULL, .sc = &sc };
    char *resp = NULL;
    esp_err_t err;
    if (NCM_LOGIN_PLAIN) {
        char enc[NCM_UNIKEY_MAX * 3 + 8];
        char body[NCM_UNIKEY_MAX * 3 + 32];
        url_encode(enc, sizeof(enc), key);
        snprintf(body, sizeof(body), "key=%s&type=3", enc);
        err = ncm_post(NCM_PATH_QR_POLL, body, NCM_T_PLAIN, &req, &resp);
    } else {
        char *body = qr_poll_body(key);
        if (body == NULL) return ESP_ERR_NO_MEM;
        err = ncm_post(NCM_PATH_QR_POLL, body, NCM_T_WEAPI, &req, &resp);
        free(body);
    }
    if (err != ESP_OK) {
        set_cookies_free(&sc);
        return err;
    }
    int code = 0;
    *out_code = ncm_resp_qr_poll(resp, (const char *const *)sc.v, sc.n, out_cookie, cap, &code);
    if (code == 803) {
        /* 授权成功: 服务器下发了哪些 cookie(逐条体检: 名字、长度、值里有没有回车换行等, 不含值)、
         * 罐里收下了哪些 */
        char names[384];
        char diag[160];
        ncm_resp_cookie_jar_names(out_cookie, names, sizeof(names));
        ESP_LOGI(TAG, "authed response: %d set-cookies -> jar (%u bytes): %s", sc.n,
                 (unsigned)(out_cookie != NULL ? strlen(out_cookie) : 0), names);
        for (int i = 0; i < sc.n; i++) {
            ncm_resp_cookie_diag(sc.v[i], diag, sizeof(diag));
            ESP_LOGI(TAG, "  set-cookie[%d]: %s", i, diag);
        }
    }
    if (*out_code == NCM_QR_VERIFY || *out_code == NCM_QR_OTHER) {
        /* 被拒或看不懂的返回: 把服务器给的说明和验证地址记下来(不含凭据) */
        ncm_qr_detail_t d;
        ncm_resp_qr_detail(resp, &d);
        ESP_LOGW(TAG, "qr poll: code %d, verifyType %d, message=\"%s\"%s%s", code, d.verify_type,
                 d.message, d.url[0] != 0 ? ", url: " : "", d.url);
    }
    free(resp);
    set_cookies_free(&sc);
    ESP_LOGI(TAG, "qr poll: code %d%s%s", code, *out_code == NCM_QR_AUTHED ? ", cookie " : "",
             *out_code == NCM_QR_AUTHED ? (out_cookie != NULL && out_cookie[0] != 0 ? "ok" : "MISSING") : "");
    return ESP_OK;
}

/* weapi 请求体的 csrf_token: 取罐里的 __csrf(登录后服务器会给, 两者要对得上); 没有就留空 */
static void weapi_body(char *out, size_t cap, const char *cookie)
{
    out[0] = 0;
    char v[64];
    if (cookie != NULL && ncm_resp_cookie_jar_get(cookie, "__csrf", v, sizeof(v))) {
        bool hex = v[0] != 0;
        for (const char *q = v; *q; q++) {
            if (!((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') || (*q >= 'A' && *q <= 'F'))) hex = false;
        }
        if (hex) {
            snprintf(out, cap, "{\"csrf_token\":\"%s\"}", v);
            return;
        }
    }
    snprintf(out, cap, "{\"csrf_token\":\"\"}");
}

static void log_account(const ncm_account_resp_t *out, char *resp)   /* 用完负责 free */
{
    if (!out->logged_in) {
        /* 没登录: 把服务器给的说明记下来(可能是风控 / 需要重新登录), 不含凭据 */
        ncm_qr_detail_t d;
        ncm_resp_qr_detail(resp, &d);
        ESP_LOGW(TAG, "account: not logged in, code=%d, message=\"%s\"%s%s", out->code, d.message,
                 d.url[0] != 0 ? ", url: " : "", d.url);
    }
    free(resp);
    ESP_LOGI(TAG, "account: code=%d logged_in=%d uid=%" PRIu64 " nickname_len=%u", out->code,
             (int)out->logged_in, out->uid, (unsigned)strlen(out->nickname));
}

esp_err_t app_ncm_account_t(const char *cookie, ncm_transport_t t, ncm_account_resp_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (t == NCM_T_PLAIN && !NCM_LOGIN_PLAIN) t = NCM_T_WEAPI;
    char body[96];
    const char *path = NCM_PATH_ACCOUNT;
    if (t == NCM_T_PLAIN) {
        strcpy(body, "");
    } else {
        weapi_body(body, sizeof(body), cookie);
        path = NCM_PATH_ACCOUNT_W;
    }
    ncm_set_cookies_t sc = {0};
    ncm_req_t req = { .cookie = cookie, .sc = &sc };
    char *resp = NULL;
    esp_err_t err = ncm_post(path, body, t, &req, &resp);
    set_cookies_free(&sc);
    if (err != ESP_OK) {
        return err;
    }
    int rc = ncm_resp_account(resp, out);
    if (rc != 0) {
        ESP_LOGW(TAG, "account: json parse fail (%u bytes)", (unsigned)strlen(resp));
        free(resp);
        return ESP_FAIL;
    }
    log_account(out, resp);
    return ESP_OK;
}

esp_err_t app_ncm_account(const char *cookie, ncm_account_resp_t *out)
{
    return app_ncm_account_t(cookie, NCM_LOGIN_PLAIN ? NCM_T_PLAIN : NCM_T_WEAPI, out);
}

esp_err_t app_ncm_login_refresh_t(char *cookie, size_t cap, ncm_transport_t t)
{
    if (cookie == NULL || cap == 0 || cookie[0] == 0) return ESP_ERR_INVALID_ARG;
    if (t == NCM_T_PLAIN && !NCM_LOGIN_PLAIN) t = NCM_T_WEAPI;
    char body[96];
    const char *path = NCM_PATH_REFRESH;
    if (t == NCM_T_PLAIN) {
        strcpy(body, "");
    } else {
        weapi_body(body, sizeof(body), cookie);
        path = NCM_PATH_REFRESH_W;
    }
    ncm_set_cookies_t sc = {0};
    ncm_req_t req = { .cookie = cookie, .sc = &sc };
    char *resp = NULL;
    esp_err_t err = ncm_post(path, body, t, &req, &resp);
    if (err != ESP_OK) {
        set_cookies_free(&sc);
        return err;
    }
    int code = 0;
    ncm_qr_detail_t d;
    ncm_resp_qr_detail(resp, &d);              /* 顺便取 message */
    {
        cJSON *root = cJSON_Parse(resp);
        if (root != NULL) {
            cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "code");
            if (cJSON_IsNumber(c)) code = c->valueint;
            cJSON_Delete(root);
        }
    }
    free(resp);
    /* 服务器新下发的 cookie 合并进罐(同名覆盖); 放不下的那几条不收 */
    int added = 0;
    for (int i = 0; i < sc.n; i++) {
        if (ncm_resp_cookie_jar_add(cookie, cap, sc.v[i])) added++;
    }
    char names[384];
    ncm_resp_cookie_jar_names(cookie, names, sizeof(names));
    ESP_LOGI(TAG, "token refresh(%s): code=%d, message=\"%s\", %d set-cookies (%d merged), jar now: %s",
             t == NCM_T_PLAIN ? "plain" : "weapi", code, d.message, sc.n, added, names);
    for (int i = 0; i < sc.n; i++) {
        ncm_resp_cookie_diag(sc.v[i], names, sizeof(names));
        ESP_LOGI(TAG, "  set-cookie[%d]: %s", i, names);
    }
    set_cookies_free(&sc);
    return (code == 200) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t app_ncm_login_refresh(char *cookie, size_t cap)
{
    return app_ncm_login_refresh_t(cookie, cap, NCM_LOGIN_PLAIN ? NCM_T_PLAIN : NCM_T_WEAPI);
}

const char *app_ncm_login_transport(void)
{
    return NCM_LOGIN_PLAIN ? "plain-api" : "weapi";
}

/* ==================== M3: 歌单 / 歌曲 / 播放地址 ====================
 * 接口口径照 api-enhanced 的 module_user_playlist / playlist_detail / song_detail / song_url
 * (路径、参数、各自的加密方式), 见 include/app_ncm.h 的说明。三个接口都要登录态, 真实返回
 * 形态是 2026-11-28 在已登录的板上探测后定下来的(docs/开发台账.md 批次 M3)。 */

/* 歌单详情请求里的 n 是"带几首歌的详情回来"。api-enhanced 用 100000(全带), 我们只要全部歌曲 id
 * (trackIds), 详情另外分批取。2026-11-28 板上实测: n=100000 时 369 首的歌单响应读了几 MB 后停住
 * (超时, 见 ncm_post); 改用 n=1 后 trackIds 是否拿全由 `ncm probe 2` 核对 */
#define NCM_TRACKIDS_N      1
#define NCM_DETAIL_N        100000     /* 只给探测用: 与 n=1 对比 */
/* 歌曲详情每批多少首不写死: 第一批 25 首, 之后按实测下载速度放大(见 next_batch_size) */
#define NCM_LIB_TIMEOUT_MS  30000       /* 歌单请求的收发超时: 丢包路径上一次停顿可能超过 12 秒 */
/* 取播放地址要的码率(DESIGN.md §5.3): api-enhanced 用 999000, 那是"最高音质" —— 板上实测 VIP 账号
 * 拿到的是 FLAC(1081kbps), 播放器只解 MP3; 320000 拿到 320k 的 MP3 */
#define NCM_URL_BR          320000
#define NCM_LIB_RESP_MAX    (4 * 1024 * 1024)
#define NCM_LIB_SONG_MAX    10000       /* 最多载入多少首(歌单再大也只取这些) */
#define NCM_LIB_RETRY       3           /* 载入失败自动重试几次(间隔 3 / 6 秒) */
#define NCM_SHAPE_LOG_MAX   1400        /* 探测时形态描述的上限 */

/* 每个接口上次成功的发法: 起初照 api-enhanced 的口径, 失败就换另一种, 之后直接用成功的那个 */
static ncm_transport_t s_tr_playlist = NCM_T_WEAPI;    /* user/playlist:     api-enhanced 用 weapi */
static ncm_transport_t s_tr_trackids = NCM_T_PLAIN;    /* v6/playlist/detail: 默认(明文) */
static ncm_transport_t s_tr_detail = NCM_T_WEAPI;      /* v3/song/detail:    api-enhanced 用 weapi */
static ncm_transport_t s_tr_url = NCM_T_PLAIN;         /* song/enhance/player/url: 默认(明文) */
static ncm_transport_t s_tr_likelist = NCM_T_PLAIN;     /* song/like/get:            默认(明文) */

/* 解析回调: 返回 NCM_RESP_*; 通过 ctx 拿参数、写结果 */
typedef int (*ncm_parse_fn)(const char *json, void *ctx);

/* 一次调用里解析失败时, 把响应的大概样子记下来(不含歌曲内容: 顶层 code + 形态) */
static void log_shape(const char *what, const char *json, int prc)
{
    int code = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root != NULL) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "code");
        if (cJSON_IsNumber(c)) code = (int)c->valuedouble;
        cJSON_Delete(root);
    }
    char *shape = malloc(NCM_SHAPE_LOG_MAX);
    if (shape == NULL) {
        ESP_LOGW(TAG, "%s: parse rc=%d, code=%d", what, prc, code);
        return;
    }
    ncm_resp_shape(json, 3, shape, NCM_SHAPE_LOG_MAX);
    ESP_LOGW(TAG, "%s: parse rc=%d, code=%d, shape:", what, prc, code);
    /* 分段打(每段 200 字节以内), 免得一行太长 */
    size_t len = strlen(shape);
    for (size_t off = 0; off < len; off += 200) {
        ESP_LOGW(TAG, "  %.*s", (int)((len - off) < 200 ? (len - off) : 200), shape + off);
    }
    free(shape);
}

/* 同一个接口的两种发法: 先用 want, 看不懂回应就换另一种。
 *   传输层出错(连不上 / HTTP 非 200 / 响应没收全): 不换发法, 直接报错 —— 换了也一样;
 *   回应看不懂(不是 JSON、形态不对): 换另一种发法再试一次。
 * 成功返回 ESP_OK, *used 是用上的发法 */
static esp_err_t ncm_call(const char *path_plain, const char *path_weapi,
                         const char *form, const char *json_body,
                         ncm_transport_t want, const char *cookie, size_t resp_max,
                         ncm_parse_fn parse, void *ctx, ncm_transport_t *used)
{
    host_adapt();
    ncm_transport_t order[2] = { want, (want == NCM_T_PLAIN) ? NCM_T_WEAPI : NCM_T_PLAIN };
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 2; i++) {
        ncm_transport_t t = order[i];
        ncm_set_cookies_t sc = {0};
        ncm_req_t req = { .cookie = cookie, .sc = &sc, .resp_max = resp_max,
                          .timeout_ms = NCM_LIB_TIMEOUT_MS };
        char *resp = NULL;
        err = ncm_post(t == NCM_T_PLAIN ? path_plain : path_weapi,
                       t == NCM_T_PLAIN ? form : json_body, t, &req, &resp);
        if (err != ESP_OK) {
            set_cookies_free(&sc);
            return err;
        }
        int prc = parse(resp, ctx);
        if (prc != NCM_RESP_OK) log_shape(t == NCM_T_PLAIN ? path_plain : path_weapi, resp, prc);
        free(resp);
        set_cookies_free(&sc);
        if (prc == NCM_RESP_OK) {
            *used = t;
            return ESP_OK;
        }
        err = ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

typedef struct { ncm_playlist_t *out; } ctx_playlist_t;
static int parse_playlist(const char *json, void *ctx)
{
    return ncm_resp_liked_playlist(json, ((ctx_playlist_t *)ctx)->out);
}

typedef struct { uint64_t *ids; size_t max; size_t *count; uint32_t *total; } ctx_ids_t;
static int parse_ids(const char *json, void *ctx)
{
    ctx_ids_t *c = ctx;
    return ncm_resp_playlist_track_ids(json, c->ids, c->max, c->count, c->total);
}

typedef struct { ncm_song_info_t *out; size_t max; size_t *count; size_t *skipped; } ctx_songs_t;
static int parse_songs(const char *json, void *ctx)
{
    ctx_songs_t *c = ctx;
    return ncm_resp_songs_detail(json, c->out, c->max, c->count, c->skipped);
}

typedef struct { ncm_song_url_t *out; } ctx_url_t;
static int parse_url(const char *json, void *ctx)
{
    return ncm_resp_song_url(json, ((ctx_url_t *)ctx)->out);
}

#define NCM_PATH_PLAYLISTS   "/api/user/playlist"
#define NCM_PATH_PLAYLISTS_W "/weapi/user/playlist"
#define NCM_PATH_TRACKIDS    "/api/v6/playlist/detail"
#define NCM_PATH_TRACKIDS_W  "/weapi/v6/playlist/detail"
#define NCM_PATH_DETAIL      "/api/v3/song/detail"
#define NCM_PATH_DETAIL_W    "/weapi/v3/song/detail"
#define NCM_PATH_SONGURL     "/api/song/enhance/player/url"
#define NCM_PATH_SONGURL_W   "/weapi/song/enhance/player/url"
#define NCM_PATH_LIKELIST     "/api/song/like/get"
#define NCM_PATH_LIKELIST_W   "/weapi/song/like/get"

esp_err_t app_ncm_liked_playlist(const char *cookie, uint64_t uid, ncm_playlist_t *out)
{
    if (cookie == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    char form[96], body[128];
    snprintf(form, sizeof(form), "uid=%llu&limit=30&offset=0&includeVideo=true", (unsigned long long)uid);
    snprintf(body, sizeof(body),
             "{\"uid\":%llu,\"limit\":30,\"offset\":0,\"includeVideo\":true,\"csrf_token\":\"\"}",
             (unsigned long long)uid);
    ctx_playlist_t ctx = { out };
    return ncm_call(NCM_PATH_PLAYLISTS, NCM_PATH_PLAYLISTS_W, form, body, s_tr_playlist, cookie,
                    NCM_LIB_RESP_MAX, parse_playlist, &ctx, &s_tr_playlist);
}

/* "喜欢的音乐"的歌曲 id(主路径): 响应只有几 KB。limit 参数在这里也试过没有用(服务器照样回全部
 * 歌单), 所以下面"歌单列表 + 歌单详情"那条兜底路一上来就是 150KB */
typedef struct { uint64_t *ids; size_t max; size_t *count; } ctx_like_t;
static int parse_like(const char *json, void *ctx)
{
    ctx_like_t *c = ctx;
    return ncm_resp_like_ids(json, c->ids, c->max, c->count);
}

esp_err_t app_ncm_liked_ids(const char *cookie, uint64_t uid, uint64_t *ids, size_t max, size_t *count)
{
    if (cookie == NULL || ids == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    char form[64], body[64];
    snprintf(form, sizeof(form), "uid=%llu", (unsigned long long)uid);
    snprintf(body, sizeof(body), "{\"uid\":%llu,\"csrf_token\":\"\"}", (unsigned long long)uid);
    ctx_like_t ctx = { ids, max, count };
    return ncm_call(NCM_PATH_LIKELIST, NCM_PATH_LIKELIST_W, form, body, s_tr_likelist, cookie,
                    NCM_LIB_RESP_MAX, parse_like, &ctx, &s_tr_likelist);
}

static esp_err_t track_ids_n(const char *cookie, uint64_t playlist_id, int n,
                            uint64_t *ids, size_t max, size_t *count, uint32_t *total)
{
    char form[96], body[128];
    snprintf(form, sizeof(form), "id=%llu&n=%d&s=0", (unsigned long long)playlist_id, n);
    snprintf(body, sizeof(body), "{\"id\":%llu,\"n\":%d,\"s\":0,\"csrf_token\":\"\"}",
             (unsigned long long)playlist_id, n);
    ctx_ids_t ctx = { ids, max, count, total };
    return ncm_call(NCM_PATH_TRACKIDS, NCM_PATH_TRACKIDS_W, form, body, s_tr_trackids, cookie,
                    NCM_LIB_RESP_MAX, parse_ids, &ctx, &s_tr_trackids);
}

esp_err_t app_ncm_playlist_song_ids(const char *cookie, uint64_t playlist_id, uint64_t *ids,
                                   size_t max, size_t *count, uint32_t *total)
{
    if (cookie == NULL || ids == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    return track_ids_n(cookie, playlist_id, NCM_TRACKIDS_N, ids, max, count, total);
}

/* 批量歌曲详情的请求参数 c: '[{"id":1},{"id":2},…]'。*json_body / *form malloc, 调用方 free */
static esp_err_t build_detail_bodies(const uint64_t *ids, size_t n, char **json_body, char **form)
{
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON *v = cJSON_CreateNumber((double)ids[i]);
        if (it == NULL || v == NULL || !cJSON_AddItemToObject(it, "id", v) || !cJSON_AddItemToArray(arr, it)) {
            cJSON_Delete(arr);
            return ESP_ERR_NO_MEM;
        }
    }
    char *ctext = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (ctext == NULL) return ESP_ERR_NO_MEM;

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) { free(ctext); return ESP_ERR_NO_MEM; }
    cJSON_AddStringToObject(root, "c", ctext);
    cJSON_AddStringToObject(root, "csrf_token", "");
    *json_body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    size_t cap = strlen(ctext) * 3 + 8;
    *form = malloc(cap);
    if (*form != NULL) {
        char *p = *form;
        memcpy(p, "c=", 2);
        url_encode(p + 2, cap - 2, ctext);
    }
    free(ctext);
    if (*json_body == NULL || *form == NULL) {
        free(*json_body);
        free(*form);
        *json_body = *form = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_ncm_songs_detail(const char *cookie, const uint64_t *ids, size_t n,
                              ncm_song_info_t *out, size_t max, size_t *count, size_t *skipped)
{
    if (cookie == NULL || ids == NULL || out == NULL || count == NULL || n == 0 || n > 1000) {
        return ESP_ERR_INVALID_ARG;
    }
    char *json_body = NULL, *form = NULL;
    esp_err_t err = build_detail_bodies(ids, n, &json_body, &form);
    if (err != ESP_OK) return err;
    ctx_songs_t ctx = { out, max, count, skipped };
    err = ncm_call(NCM_PATH_DETAIL, NCM_PATH_DETAIL_W, form, json_body, s_tr_detail, cookie,
                   NCM_LIB_RESP_MAX, parse_songs, &ctx, &s_tr_detail);
    free(json_body);
    free(form);
    return err;
}

esp_err_t app_ncm_song_url(uint64_t song_id, const char *cookie, ncm_song_url_t *out)
{
    if (cookie == NULL || out == NULL || song_id == 0) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->code = -1;
    char form[96], body[128];
    snprintf(form, sizeof(form), "ids=%%5B%llu%%5D&br=%d", (unsigned long long)song_id, NCM_URL_BR);
    snprintf(body, sizeof(body), "{\"ids\":\"[%llu]\",\"br\":%d,\"csrf_token\":\"\"}",
             (unsigned long long)song_id, NCM_URL_BR);
    ctx_url_t ctx = { out };
    return ncm_call(NCM_PATH_SONGURL, NCM_PATH_SONGURL_W, form, body, s_tr_url, cookie,
                   NCM_LIB_RESP_MAX, parse_url, &ctx, &s_tr_url);
}

/* ==================== M3: 歌单缓存 + ncm 任务 ====================
 * ncm 任务(栈在 PSRAM, 见 cube_tasks.h)是歌单数据的唯一主人: 载入歌单、应答播放器的取地址请求。
 * 别的任务只通过下面的只读接口拿数据。登录 cookie 不在这里留存: 每次发请求前经 s_deps
 * 取一份到栈上, 用完清零(取的动作由登录态任务代做 —— 它的栈在内部 RAM, 可以读闪存)。 */

enum { NCM_Q_LOAD = 1, NCM_Q_UNLOAD, NCM_Q_URL, NCM_Q_PROBE, NCM_Q_FAKE };
typedef struct {
    uint8_t  cmd;
    uint64_t song_id;
    int32_t  arg;
} ncm_qmsg_t;

typedef struct {
    ncm_playlist_t     pl;         /* "喜欢的音乐"歌单 */
    ncm_song_info_t   *songs;      /* 歌曲(PSRAM); 载入一开始就换上, 之后只往里填 */
    size_t             count;      /* 已经拿到详情的首数(载入中逐批增加) */
    uint32_t           total;      /* 歌单里的歌曲数 */
    volatile cube_lib_state_t state;
    /* 换新数组时界面可能还在读旧的: 旧的那一代留到下一次载入才释放 */
    ncm_song_info_t *older;        /* 上上代(这次载入时释放) */
    ncm_song_info_t *prev;         /* 上一代 */
} ncm_lib_t;

static ncm_lib_t s_lib;                    /* 写: 只在 ncm 任务; 读: 任意任务(标量和指针) */
static SemaphoreHandle_t s_lib_lock;       /* 换数组 / 释放旧数组 与 别的任务整首拷贝 互斥(只锁一小段) */
static QueueHandle_t s_q;                  /* 命令队列 */
static QueueHandle_t s_url_q;              /* 取地址的结果 */
static TaskHandle_t s_ncm_task;
static ncm_deps_t s_deps;
static unsigned s_ncm_stack_hw = 0xFFFFFFFFu;

static void lib_publish(void)
{
    cube_library_evt_t evt = { .state = (uint8_t)s_lib.state,
                               .count = (uint32_t)((s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING)
                                                       ? s_lib.count : 0),
                               .total = s_lib.total };
    cube_event_publish(CUBE_EVT_LIBRARY, &evt, sizeof(evt));
}

static void set_lib_state(cube_lib_state_t st)
{
    if (s_lib.state == st) return;
    s_lib.state = st;
    ESP_LOGI(TAG, "library: %s (%u / %u songs)", cube_lib_state_word(st), (unsigned)s_lib.count,
             (unsigned)(st == CUBE_LIB_READY ? s_lib.total : 0));
    lib_publish();
}

static void lib_unload(void)
{
    s_lib.count = 0;                       /* 先对外不可读, 再动数组 */
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(s_lib.older);
    s_lib.older = s_lib.prev;
    s_lib.prev = s_lib.songs;
    s_lib.songs = NULL;
    xSemaphoreGive(s_lib_lock);
    s_lib.total = 0;
    memset(&s_lib.pl, 0, sizeof(s_lib.pl));
    set_lib_state(CUBE_LIB_NONE);
}

/* 下一批取多少首详情: 第一批小(界面尽快有东西显示), 之后按这条路实测的下载速度放大。
 * 好路径(≥100KB/s)上 25 + 150 + 150 + … 和以前 4 批差不多; 坏路径上每批只有 55KB, 一批到了
 * 界面就多 25 首 */
static void serve_url(uint64_t song_id);

/* 载入歌单的各步之间调: 有取地址的请求排着队就先办。列表是边载入边能点的, 不能让点歌等到
 * 整次载入完(慢路径上那是好几分钟) */
static void serve_url_if_pending(void)
{
    ncm_qmsg_t m;
    while (xQueuePeek(s_q, &m, 0) == pdTRUE && m.cmd == NCM_Q_URL) {
        if (xQueueReceive(s_q, &m, 0) != pdTRUE) break;
        serve_url(m.song_id);
    }
}

static size_t next_batch_size(void)
{
    int kbps = s_host_stat[s_host_pref].kbps;
    if (s_lib.count == 0) return 25;
    if (kbps >= 100) return 150;
    if (kbps >= 30) return 50;
    return 25;
}

static void lib_publish_progress(void)
{
    cube_library_evt_t evt = { .state = CUBE_LIB_LOADING, .count = (uint32_t)s_lib.count, .total = s_lib.total };
    cube_event_publish(CUBE_EVT_LIBRARY, &evt, sizeof(evt));
}

/* 载入一次: 找到"喜欢的音乐"歌单 → 全部歌曲 id → 分批取详情(每批一到就对外可见)。
 * 成功返回 ESP_OK(READY 或 EMPTY); ESP_ERR_NOT_FOUND = 没有登录态; 其他 = 失败 */
static esp_err_t lib_load_once(char *cookie)
{
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err != ESP_OK) {
        return (err == ESP_ERR_NOT_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    uint64_t uid = s_deps.get_uid();
    ncm_playlist_t pl;
    memset(&pl, 0, sizeof(pl));

    uint64_t *ids = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ids == NULL) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }
    size_t nids = 0;
    uint32_t total = 0;
    /* 主路径: 用户歌单列表 → "喜欢的音乐"歌单 → 它的全部歌曲 id。顺序就是 App 里看到的顺序
     * (2026-11-28 板上对比: "喜欢的歌曲"列表接口给的是同一批歌, 顺序却完全不同 —— 369 首里
     * 只有 1 首位置相同, 所以那边只留作兜底) */
    err = app_ncm_liked_playlist(cookie, uid, &pl);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "library: liked playlist id=%llu name=\"%s\" tracks=%u specialType %d",
                 (unsigned long long)pl.id, pl.name, (unsigned)pl.track_count, pl.special_type);
        err = app_ncm_playlist_song_ids(cookie, pl.id, ids, NCM_LIB_SONG_MAX, &nids, &total);
        if (err != ESP_OK) ESP_LOGW(TAG, "library: track ids failed: %s", esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        /* 兜底: "喜欢的歌曲"列表(响应只有几 KB, 但顺序和 App 不一样) */
        ESP_LOGW(TAG, "library: playlist route failed (%s); falling back to the liked-song list",
                 esp_err_to_name(err));
        memset(&pl, 0, sizeof(pl));
        err = app_ncm_liked_ids(cookie, uid, ids, NCM_LIB_SONG_MAX, &nids);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "library: liked-song list used; order differs from the app");
            total = (uint32_t)nids;
            snprintf(pl.name, sizeof(pl.name), "我喜欢的音乐");
            pl.special_type = 5;
        }
        if (err != ESP_OK) {
            free(ids);
            goto out;
        }
    }
    if (total == 0) total = (uint32_t)nids;
    ESP_LOGI(TAG, "library: %u song ids loaded (total %u%s)", (unsigned)nids, (unsigned)total,
             (nids < total) ? ", NOT all of them" : "");
    if (pl.name[0] == 0) {
        snprintf(pl.name, sizeof(pl.name), "我喜欢的音乐");
        pl.special_type = 5;
    }
    pl.track_count = total;
    serve_url_if_pending();

    /* 从这里起对外可见: 新数组换上, 已载入的首数从 0 涨起。上一代数组留到下一次载入才释放
     * (界面可能还在读它) */
    ncm_song_info_t *songs = NULL;
    if (nids != 0) {
        songs = heap_caps_calloc(nids, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (songs == NULL) {
            free(ids);
            err = ESP_ERR_NO_MEM;
            goto out;
        }
    }
    s_lib.count = 0;                       /* 先对外不可读, 再动数组 */
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(s_lib.older);
    s_lib.older = s_lib.prev;
    s_lib.prev = s_lib.songs;
    s_lib.songs = songs;
    xSemaphoreGive(s_lib_lock);
    s_lib.total = total;
    s_lib.pl = pl;
    lib_publish_progress();                 /* 重新载入时: 告诉界面旧的那一份作废了 */

    size_t filled = 0;
    for (size_t off = 0; off < nids;) {
        serve_url_if_pending();
        size_t want = next_batch_size();
        size_t n = (nids - off < want) ? (nids - off) : want;
        size_t got = 0, skipped = 0;
        err = app_ncm_songs_detail(cookie, ids + off, n, songs + filled, nids - filled, &got, &skipped);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "library: songs detail batch at %u failed: %s", (unsigned)off, esp_err_to_name(err));
            if (filled == 0) {               /* 一首都没拿到: 整次载入按失败算(由上层重试) */
                free(ids);
                goto out;
            }
            break;                           /* 已经有一部分: 就用这些 */
        }
        if (skipped != 0) ESP_LOGW(TAG, "library: batch at %u: %u songs skipped", (unsigned)off, (unsigned)skipped);
        filled += got;
        s_lib.count = filled;
        off += n;
        ESP_LOGI(TAG, "library: detail %u / %u", (unsigned)filled, (unsigned)nids);
        lib_publish_progress();
    }
    free(ids);
    ESP_LOGI(TAG, "library: %u songs loaded", (unsigned)filled);
    set_lib_state(filled != 0 ? CUBE_LIB_READY : CUBE_LIB_EMPTY);
    err = ESP_OK;
out:
    memset(cookie, 0, NCM_COOKIE_MAX);
    return err;
}

static void lib_load(void)
{
    host_pick_if_stale();
    s_lib.count = 0;                        /* 旧的那一份从现在起不可读(内存还留着, 下一次载入才释放) */
    set_lib_state(CUBE_LIB_LOADING);
    char cookie[NCM_COOKIE_MAX];
    for (int attempt = 1; attempt <= NCM_LIB_RETRY; attempt++) {
        esp_err_t err = lib_load_once(cookie);
        if (err == ESP_OK) return;
        if (err == ESP_ERR_NOT_FOUND) {          /* 没有登录态: 不重试 */
            set_lib_state(CUBE_LIB_NONE);
            return;
        }
        if (attempt < NCM_LIB_RETRY) vTaskDelay(pdMS_TO_TICKS(3000 * attempt));
    }
    set_lib_state(CUBE_LIB_ERROR);
}

/* 播放器要一首歌的地址: 结果放进结果队列(带不带地址都是一种结果) */
static void serve_url(uint64_t song_id)
{
    host_pick_if_stale();
    ncm_url_result_t r = { .song_id = song_id, .err = ESP_FAIL, .ok = false };
    r.url.code = -1;
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err == ESP_OK) {
        err = app_ncm_song_url(song_id, cookie, &r.url);
    }
    memset(cookie, 0, NCM_COOKIE_MAX);
    r.err = err;
    if (err == ESP_OK) {
        r.ok = r.url.ok;
        ESP_LOGI(TAG, "url for song %llu: %s (code %d, type %s, level %s, br %d, %u bytes, %s, expi %d s)",
                 (unsigned long long)song_id, r.ok ? "ok" : "NOT playable", r.url.code, r.url.type,
                 r.url.level, r.url.br, (unsigned)r.url.size, r.url.trial ? "trial only" : "full",
                 (int)r.url.expi_s);
    } else {
        ESP_LOGW(TAG, "url for song %llu: request failed: %s", (unsigned long long)song_id,
                 esp_err_to_name(err));
    }
    if (xQueueSend(s_url_q, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "url result queue full, dropped");
    }
}

/* ---- 探测(CLI `ncm probe`): 逐个接口发一次, 记响应的大小、顶层 code、形态(不含歌曲内容) ---- */
static void probe_one(const char *name, const char *path_plain, const char *path_weapi,
                      const char *form, const char *json_body, ncm_transport_t want, const char *cookie,
                      char *shape_out, size_t shape_cap)
{
    ncm_transport_t order[2] = { want, (want == NCM_T_PLAIN) ? NCM_T_WEAPI : NCM_T_PLAIN };
    for (int i = 0; i < 2; i++) {
        ncm_transport_t t = order[i];
        ncm_set_cookies_t sc = {0};
        ncm_req_t req = { .cookie = cookie, .sc = &sc, .resp_max = NCM_LIB_RESP_MAX,
                          .timeout_ms = NCM_LIB_TIMEOUT_MS };
        char *resp = NULL;
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = ncm_post(t == NCM_T_PLAIN ? path_plain : path_weapi,
                                 t == NCM_T_PLAIN ? form : json_body, t, &req, &resp);
        set_cookies_free(&sc);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "probe %s via %s: %s", name, t == NCM_T_PLAIN ? "plain" : "weapi",
                     esp_err_to_name(err));
            continue;
        }
        int code = 0;
        cJSON *root = cJSON_Parse(resp);
        if (root != NULL) {
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "code");
            if (cJSON_IsNumber(c)) code = (int)c->valuedouble;
            cJSON_Delete(root);
        }
        ESP_LOGI(TAG, "probe %s via %s: %u bytes, code %d, %d ms", name,
                 t == NCM_T_PLAIN ? "plain" : "weapi", (unsigned)strlen(resp), code,
                 (int)((esp_timer_get_time() - t0) / 1000));
        ncm_resp_shape(resp, 4, shape_out, shape_cap);
        size_t len = strlen(shape_out);
        for (size_t off = 0; off < len; off += 200) {
            ESP_LOGI(TAG, "  %.*s", (int)((len - off) < 200 ? (len - off) : 200), shape_out + off);
        }
        free(resp);
        if (code == 200) return;                /* 通了就不再试另一种发法 */
    }
}

static void probe(int step)
{
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "probe %d: no login cookie (%s)", step, esp_err_to_name(err));
        return;
    }
    char *shape = malloc(NCM_SHAPE_LOG_MAX);
    if (shape == NULL) return;
    ncm_playlist_t pl;
    uint64_t uid = s_deps.get_uid();
    char form[96], body[128];
    if (step == 1 || step == 0) {
        snprintf(form, sizeof(form), "uid=%llu&limit=30&offset=0&includeVideo=true", (unsigned long long)uid);
        snprintf(body, sizeof(body),
                 "{\"uid\":%llu,\"limit\":30,\"offset\":0,\"includeVideo\":true,\"csrf_token\":\"\"}",
                 (unsigned long long)uid);
        probe_one("user/playlist", NCM_PATH_PLAYLISTS, NCM_PATH_PLAYLISTS_W, form, body,
                  s_tr_playlist, cookie, shape, NCM_SHAPE_LOG_MAX);
    }
    if (step == 2 || step == 0) {
        if (app_ncm_liked_playlist(cookie, uid, &pl) != ESP_OK) {
            ESP_LOGW(TAG, "probe: liked playlist not found");
        } else {
            /* 歌单详情: 先试 n=1(响应里只有歌曲 id, 不带每首的详情); 拿不全再试 n=100000
             * (api-enhanced 的口径; 大歌单的响应有上 MB) */
            uint64_t *ids = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (ids != NULL) {
                const int ns[] = { 1, NCM_DETAIL_N };
                bool complete = false;
                for (size_t k = 0; k < 2 && !complete; k++) {
                    snprintf(form, sizeof(form), "id=%llu&n=%d&s=0", (unsigned long long)pl.id, ns[k]);
                    snprintf(body, sizeof(body), "{\"id\":%llu,\"n\":%d,\"s\":0,\"csrf_token\":\"\"}",
                             (unsigned long long)pl.id, ns[k]);
                    char name[32];
                    snprintf(name, sizeof(name), "playlist/detail n=%d", ns[k]);
                    probe_one(name, NCM_PATH_TRACKIDS, NCM_PATH_TRACKIDS_W, form, body, s_tr_trackids,
                              cookie, shape, NCM_SHAPE_LOG_MAX);
                    size_t count = 0;
                    uint32_t total = 0;
                    if (track_ids_n(cookie, pl.id, ns[k], ids, NCM_LIB_SONG_MAX, &count, &total) == ESP_OK) {
                        ESP_LOGI(TAG, "  -> parsed: %u ids (max %u), trackCount %u", (unsigned)count,
                                 (unsigned)NCM_LIB_SONG_MAX, (unsigned)total);
                        complete = (uint32_t)count >= total;
                    }
                }
                free(ids);
            }
        }
    }
    if (step == 3 || step == 0) {
        /* 歌曲详情: 当前库里的前 3 首(库里没有就先不出) */
        if (s_lib.count == 0) {
            ESP_LOGW(TAG, "probe: library empty, load it first (`ncm load`)");
        } else {
            char *jb = NULL, *fm = NULL;
            uint64_t three[3];
            size_t n = s_lib.count < 3 ? s_lib.count : 3;
            for (size_t i = 0; i < n; i++) three[i] = s_lib.songs[i].id;
            if (build_detail_bodies(three, n, &jb, &fm) == ESP_OK) {
                probe_one("song/detail", NCM_PATH_DETAIL, NCM_PATH_DETAIL_W, fm, jb, s_tr_detail, cookie,
                          shape, NCM_SHAPE_LOG_MAX);
                free(jb);
                free(fm);
            }
        }
    }
    if (step == 6) {
        /* 顺序对比: 喜欢列表 vs 歌单详情的 trackIds(两种拿法给出的顺序是不是同一条、是不是相反) */
        uint64_t *a = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint64_t *b = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t na = 0, nb = 0;
        uint32_t total = 0;
        if (a == NULL || b == NULL ||
            app_ncm_liked_ids(cookie, uid, a, NCM_LIB_SONG_MAX, &na) != ESP_OK ||
            app_ncm_liked_playlist(cookie, uid, &pl) != ESP_OK ||
            app_ncm_playlist_song_ids(cookie, pl.id, b, NCM_LIB_SONG_MAX, &nb, &total) != ESP_OK) {
            ESP_LOGW(TAG, "order: request failed");
        } else {
            size_t same = 0, rev = 0, common = 0;
            for (size_t i = 0; i < na && i < nb; i++) {
                if (a[i] == b[i]) same++;
                if (a[i] == b[nb - 1 - i]) rev++;
            }
            for (size_t i = 0; i < na; i++) {
                for (size_t j = 0; j < nb; j++) {
                    if (a[i] == b[j]) { common++; break; }
                }
            }
            ESP_LOGI(TAG, "order: liked %u, playlist %u, common %u; same position %u, reversed position %u",
                     (unsigned)na, (unsigned)nb, (unsigned)common, (unsigned)same, (unsigned)rev);
            for (int k = 0; k < 5; k++) {
                ESP_LOGI(TAG, "order: [%d] liked %llu  playlist %llu  playlist-rev %llu", k,
                         (unsigned long long)(k < (int)na ? a[k] : 0), (unsigned long long)(k < (int)nb ? b[k] : 0),
                         (unsigned long long)(k < (int)nb ? b[nb - 1 - (size_t)k] : 0));
            }
        }
        free(a);
        free(b);
    }
    if (step == 5 || step == 0) {
        snprintf(form, sizeof(form), "uid=%llu", (unsigned long long)uid);
        snprintf(body, sizeof(body), "{\"uid\":%llu,\"csrf_token\":\"\"}", (unsigned long long)uid);
        probe_one("song/like/get", NCM_PATH_LIKELIST, NCM_PATH_LIKELIST_W, form, body, s_tr_likelist, cookie,
                  shape, NCM_SHAPE_LOG_MAX);
    }
    if (step == 4 || step == 0) {
        if (s_lib.count == 0) {
            ESP_LOGW(TAG, "probe: library empty, load it first (`ncm load`)");
        } else {
            uint64_t id = s_lib.songs[0].id;
            snprintf(form, sizeof(form), "ids=%%5B%llu%%5D&br=%d", (unsigned long long)id, NCM_URL_BR);
            snprintf(body, sizeof(body), "{\"ids\":\"[%llu]\",\"br\":%d,\"csrf_token\":\"\"}",
                     (unsigned long long)id, NCM_URL_BR);
            probe_one("song/url", NCM_PATH_SONGURL, NCM_PATH_SONGURL_W, form, body, s_tr_url, cookie,
                      shape, NCM_SHAPE_LOG_MAX);
        }
    }
    free(shape);
    memset(cookie, 0, NCM_COOKIE_MAX);
    ESP_LOGI(TAG, "probe %d done (ncm stack high-water %u bytes)", step,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

/* 调试: 往歌单里填 n 首编造的歌(调界面用, 不用等网络)。歌名 / 歌手是各种形态: 中文、英文、
 * 日文假名、俄文、超长(看省略号); 每 7 首有一首不可播。下一次真正载入会把它们换掉 */
static void lib_fake(int n)
{
    static const char *const names[] = {
        "测试歌曲", "Test Song", "テストソング", "Песня", "うた～テスト～",
        "这是一首名字特别特别长的歌，用来看省略号（现场版 2024 重制）",
        "ｗ 半角ｶﾅ", "Song ♪ with Symbols", "第二首", "Lied №3", "星の歌", "最后一首",
    };
    static const char *const artists[] = {
        "某人", "Test Artist", "テスト歌手", "Группа", "ずーっと長い名前のアーティストです", "组合",
        "歌手乙", "A & B",
    };
    if (n < 1) n = 1;
    if (n > 500) n = 500;
    ncm_song_info_t *songs = heap_caps_calloc((size_t)n, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (songs == NULL) {
        ESP_LOGW(TAG, "fake: no memory");
        return;
    }
    for (int i = 0; i < n; i++) {
        ncm_song_info_t *s = &songs[i];
        s->id = 1000000 + (uint64_t)i;
        snprintf(s->name, sizeof(s->name), "%s", names[i % (int)(sizeof(names) / sizeof(names[0]))]);
        snprintf(s->artist, sizeof(s->artist), "%s", artists[i % (int)(sizeof(artists) / sizeof(artists[0]))]);
        s->duration_ms = (uint32_t)(60000 + (i * 7919) % 300000);
        s->fee = (int8_t)(i % 3);
        s->priv_known = true;
        s->playable = (i % 7) != 6;
    }
    s_lib.count = 0;
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(s_lib.older);
    s_lib.older = s_lib.prev;
    s_lib.prev = s_lib.songs;
    s_lib.songs = songs;
    xSemaphoreGive(s_lib_lock);
    s_lib.count = (size_t)n;
    s_lib.total = (uint32_t)n;
    memset(&s_lib.pl, 0, sizeof(s_lib.pl));
    snprintf(s_lib.pl.name, sizeof(s_lib.pl.name), "我喜欢的音乐");
    s_lib.pl.track_count = (uint32_t)n;
    s_lib.state = CUBE_LIB_NONE;            /* 强制发一次事件(哪怕原来就是 READY): 界面要重新取数据 */
    set_lib_state(CUBE_LIB_READY);
    ESP_LOGW(TAG, "library: %d FAKE songs injected (debug only)", n);
}

static void ncm_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "ncm task up (stack %d in PSRAM)", CUBE_TASK_NCM_STACK);
    ncm_qmsg_t m;
    for (;;) {
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) continue;
        switch (m.cmd) {
        case NCM_Q_LOAD:   lib_load();   break;
        case NCM_Q_UNLOAD: lib_unload(); break;
        case NCM_Q_URL:    serve_url(m.song_id); break;
        case NCM_Q_PROBE:  probe(m.arg); break;
        case NCM_Q_FAKE:   lib_fake(m.arg); break;
        default: break;
        }
        unsigned hw = (unsigned)uxTaskGetStackHighWaterMark(NULL);
        if (hw < s_ncm_stack_hw) s_ncm_stack_hw = hw;
    }
}

/* 登录态的变化 → 要不要载入歌单(回调在登录态任务的栈上: 只往队列里丢一条消息) */
static void ncm_login_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (id != CUBE_EVT_LOGIN || data == NULL || len != sizeof(cube_login_evt_t)) return;
    const cube_login_evt_t *e = data;
    ncm_qmsg_t m = { .cmd = NCM_Q_UNLOAD };
    if (e->state == CUBE_LOGIN_LOGGED_IN) {
        if (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) return;   /* 已有了 */
        m.cmd = NCM_Q_LOAD;
    } else if (e->state != CUBE_LOGIN_COOKIE_BAD && e->state != CUBE_LOGIN_BLOCKED) {
        return;
    }
    (void)xQueueSend(s_q, &m, 0);
}

/* ==================== M3 对外接口 ==================== */

const char *cube_lib_state_word(cube_lib_state_t st)
{
    switch (st) {
    case CUBE_LIB_NONE:    return "none";
    case CUBE_LIB_LOADING: return "loading";
    case CUBE_LIB_READY:   return "ready";
    case CUBE_LIB_EMPTY:   return "empty";
    case CUBE_LIB_ERROR:   return "error";
    default:               return "?";
    }
}

esp_err_t app_ncm_start(const ncm_deps_t *deps)
{
    if (s_ncm_task != NULL) return ESP_OK;
    if (deps == NULL || deps->get_cookie == NULL || deps->get_uid == NULL || deps->logged_in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_deps = *deps;
    s_q = xQueueCreate(8, sizeof(ncm_qmsg_t));
    s_url_q = xQueueCreate(4, sizeof(ncm_url_result_t));
    s_lib_lock = xSemaphoreCreateMutex();
    if (s_q == NULL || s_url_q == NULL || s_lib_lock == NULL) return ESP_ERR_NO_MEM;
    if (cube_event_subscribe(ncm_login_evt, NULL) != ESP_OK) return ESP_ERR_NO_MEM;
    /* 栈在 PSRAM(见 cube_tasks.h): 这个任务只做网络读写和解析, 不碰闪存。设备 id 第一次要从
     * NVS 读, 趁现在还在调用者(内部 RAM 栈)的上下文里先读出来 */
    (void)device_id();
    if (xTaskCreatePinnedToCoreWithCaps(ncm_task, CUBE_TASK_NCM_NAME, CUBE_TASK_NCM_STACK, NULL,
                                        CUBE_TASK_NCM_PRIO, &s_ncm_task, CUBE_TASK_NCM_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_ncm_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    /* 已经登录着(开机恢复登录态在先): 直接载入 */
    if (s_deps.logged_in()) {
        ncm_qmsg_t m = { .cmd = NCM_Q_LOAD };
        (void)xQueueSend(s_q, &m, 0);
    }
    return ESP_OK;
}

esp_err_t app_ncm_lib_reload(void)
{
    if (s_ncm_task == NULL) return ESP_ERR_INVALID_STATE;
    ncm_qmsg_t m = { .cmd = NCM_Q_LOAD };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t app_ncm_request_url(uint64_t song_id)
{
    if (s_ncm_task == NULL || song_id == 0) return ESP_ERR_INVALID_STATE;
    ncm_qmsg_t m = { .cmd = NCM_Q_URL, .song_id = song_id };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool app_ncm_url_result(ncm_url_result_t *out, TickType_t wait)
{
    return out != NULL && s_url_q != NULL && xQueueReceive(s_url_q, out, wait) == pdTRUE;
}

cube_lib_state_t app_ncm_lib_state(void)
{
    return s_lib.state;
}

/* 已载入的首数: 载入中(LOADING)也在涨, 界面可以边到边显示; 载入完(READY)是全部 */
size_t app_ncm_lib_count(void)
{
    return (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) ? s_lib.count : 0;
}

const ncm_song_info_t *app_ncm_lib_song(size_t index)
{
    if ((s_lib.state != CUBE_LIB_READY && s_lib.state != CUBE_LIB_LOADING) || index >= s_lib.count) {
        return NULL;
    }
    return &s_lib.songs[index];
}

const ncm_playlist_t *app_ncm_lib_playlist(void)
{
    return (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) ? &s_lib.pl : NULL;
}

/* 整首拷给别的任务(界面在 LVGL 任务里读): 拷贝期间数组不会被换掉 / 释放 */
bool app_ncm_lib_song_copy(size_t index, ncm_song_info_t *out)
{
    if (out == NULL || s_lib_lock == NULL) return false;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(200)) != pdTRUE) return false;
    bool ok = (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) &&
              index < s_lib.count && s_lib.songs != NULL;
    if (ok) *out = s_lib.songs[index];
    xSemaphoreGive(s_lib_lock);
    return ok;
}

/* 播放器试过某一首: 取不到地址。记下来, 界面把这一行置灰(只是改一个字节, 和界面的读并发无害) */
void app_ncm_lib_mark_unplayable(size_t index)
{
    if (s_lib.state != CUBE_LIB_READY || index >= s_lib.count) return;
    s_lib.songs[index].playable = false;
    s_lib.songs[index].priv_known = true;
}

esp_err_t app_ncm_debug(int cmd, int64_t arg)
{
    if (s_ncm_task == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t qcmd;
    switch (cmd) {
    case NCM_DEBUG_LOAD:   qcmd = NCM_Q_LOAD;   break;
    case NCM_DEBUG_UNLOAD: qcmd = NCM_Q_UNLOAD; break;
    case NCM_DEBUG_PROBE:  qcmd = NCM_Q_PROBE;  break;
    case NCM_DEBUG_FAKE:   qcmd = NCM_Q_FAKE;   break;
    default: return ESP_ERR_INVALID_ARG;        /* 取地址不走这里(播放中会乱) */
    }
    ncm_qmsg_t m = { .cmd = qcmd, .arg = (int32_t)arg };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

unsigned app_ncm_stack_high_water(void)
{
    return s_ncm_stack_hw;
}
