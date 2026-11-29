/*
 * ncm_http.c —— 网易云接口的 HTTP 传输(职责与约定见 ncm_http.h; 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 这一段的验证状态(如实): 域名切换、两种发法、明文 api 的请求样式、各阶段耗时都是 2026-11-28 在
 * 板上实测出来的(docs/开发台账.md 批次 M2、M3); 2026-11-29 拆分时把 ncm_post_once 拆成"发送 / 接收"两半、
 * 给域名的选择状态加了锁, 行为按上面的日志逐条对过。
 */
#include "ncm_http.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <time.h>

#include "sdkconfig.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"             /* 域名快慢探测 */
#include "lwip/sockets.h"

#include "cubecore.h"              /* cube_wipe */
#include "app_kv.h"                /* 设备 id 存在 NVS 里 */
#include "ncm_weapi.h"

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

/* 域名的选择状态被两个任务共用(登录接口跑在登录态任务、歌单接口跑在 ncm 任务)。2026-11-29 之前这里
 * 没有锁, 注释写的是"都只写 0 / 1, 抢着写无害" —— 但吞吐记录 s_host_stat 是多字节的, 两边同时写会读到
 * 撕开的值。现在一律在临界区里读写(只是几个标量, 临界区极短; 探测本身在锁外做) */
static portMUX_TYPE s_host_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_host_pref = 0;                 /* 当前首选: 只经 host_pref() / host_pref_set() 访问 */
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

static int host_pref(void)
{
    portENTER_CRITICAL(&s_host_mux);
    int v = s_host_pref;
    portEXIT_CRITICAL(&s_host_mux);
    return v;
}

static void host_pref_set(int v)
{
    portENTER_CRITICAL(&s_host_mux);
    s_host_pref = v;
    portEXIT_CRITICAL(&s_host_mux);
}

/* 探测两个域名的建连快慢, 按规则选首选(规则本身是纯函数 ncm_resp_host_choose, 有宿主测试) */
static void host_pick(void)
{
    int a = host_connect_ms(ncm_hosts[0]);
    int b = host_connect_ms(ncm_hosts[1]);
    int pick = ncm_resp_host_choose(a, b);
    ESP_LOGI(TAG, "hosts: %s %d ms, %s %d ms -> %s", ncm_hosts[0], a, ncm_hosts[1], b, ncm_hosts[pick]);
    host_pref_set(pick);
}

static int64_t s_host_pick_at;              /* 上次探测的时刻(esp_timer 微秒); 在 s_host_mux 里 */

/* 建连快不等于下载快(板上实测: 建连 63 毫秒, 64KB 的响应体读了 28 秒), 所以每个域名再记一笔
 * "最近一次大响应体的吞吐", 每次歌单请求之前按它调整首选 */
typedef struct { int64_t at_us; int kbps; } host_stat_t;
static host_stat_t s_host_stat[NCM_HOSTS_N];
#define NCM_HOST_STAT_TTL_US (5 * 60 * 1000000LL)   /* 吞吐记录多久过期(路径时好时坏) */
#define NCM_HOST_SLOW_KBPS   20       /* 低于它算慢路(好的时候实测 150~300 KB/s, 坏的时候 1.5~8 KB/s) */

static void host_note(int idx, int64_t t_body_start, size_t got)
{
    if (idx < 0 || idx >= NCM_HOSTS_N || got < 8192) return;    /* 小响应体测不出吞吐 */
    int64_t now = esp_timer_get_time();
    int kbps = (int)((uint64_t)got * 1000 / 1024 / (unsigned)((now - t_body_start) / 1000 > 0
                                                              ? (now - t_body_start) / 1000 : 1));
    portENTER_CRITICAL(&s_host_mux);
    s_host_stat[idx].at_us = now;
    s_host_stat[idx].kbps = kbps;
    portEXIT_CRITICAL(&s_host_mux);
}

/* 这个域名是不是"最近(5 分钟内)测出来是慢路"(没测过、或者记录过期了都不算) */
static bool host_is_slow(int idx)
{
    int64_t at;
    int kbps;
    portENTER_CRITICAL(&s_host_mux);
    at = s_host_stat[idx].at_us;
    kbps = s_host_stat[idx].kbps;
    portEXIT_CRITICAL(&s_host_mux);
    return at != 0 && esp_timer_get_time() - at < NCM_HOST_STAT_TTL_US && kbps < NCM_HOST_SLOW_KBPS;
}

static void host_stat_clear(void)
{
    portENTER_CRITICAL(&s_host_mux);
    memset(s_host_stat, 0, sizeof(s_host_stat));
    portEXIT_CRITICAL(&s_host_mux);
}

/* 每次歌单请求之前调: 当前域名刚测出来是慢路, 另一个不是"刚测出来的慢路"(没测过, 或者是快的) → 换过去 */
void ncm_host_adapt(void)
{
    int cur = host_pref(), other = (cur + 1) % NCM_HOSTS_N;
    int kbps;
    portENTER_CRITICAL(&s_host_mux);
    kbps = s_host_stat[cur].kbps;
    portEXIT_CRITICAL(&s_host_mux);
    if (host_is_slow(cur) && !host_is_slow(other)) {
        ESP_LOGW(TAG, "hosts: %s is slow (%d KB/s) -> try %s", ncm_hosts[cur], kbps, ncm_hosts[other]);
        host_pref_set(other);
    }
}

int ncm_http_kbps(void)
{
    int v;
    portENTER_CRITICAL(&s_host_mux);
    v = s_host_stat[s_host_pref].kbps;
    portEXIT_CRITICAL(&s_host_mux);
    return v;
}

void ncm_host_pick_if_stale(void)
{
    int64_t now = esp_timer_get_time();
    bool need;
    portENTER_CRITICAL(&s_host_mux);
    need = (s_host_pick_at == 0 || now - s_host_pick_at > (int64_t)NCM_HOST_REPICK_MS * 1000);
    if (need) s_host_pick_at = now;
    portEXIT_CRITICAL(&s_host_mux);
    if (need) host_pick();                 /* 探测要几秒: 在锁外做 */
}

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
    (void)ncm_resp_csrf_token(jar, csrf, sizeof(csrf));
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

void ncm_http_warmup(void)
{
#if NCM_LOGIN_PLAIN
    (void)device_id();
#endif
}

/* 响应里的 Set-Cookie(每条是头的值: "MUSIC_U=…; Max-Age=…; Path=/")。登录成功的那次
 * 响应带着登录 cookie, 所以释放前清零。sum 是全部响应头的一览, 只有名字和值的长度 */
void ncm_set_cookies_free(ncm_set_cookies_t *sc)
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


/* 请求的发送一半: 加密(weapi)、设请求头、建连、写出。成功时 http 可以接着读响应。
 * *enc_out 是加密后的请求体(调用方 free; 明文时为 NULL)。cookie 那一头用完在这里就清掉。
 * *t_open / *t_write = 建连完成、请求写完的时刻(给各阶段耗时日志用) */
static esp_err_t http_send(esp_http_client_handle_t http, const char *body, ncm_transport_t t,
                           const ncm_req_t *req, char **enc_out, int64_t *t_open, int64_t *t_write)
{
    const bool client = (t == NCM_T_PLAIN) && NCM_LOGIN_PLAIN;
    *enc_out = NULL;
    const char *payload = body;
    size_t payload_len = strlen(body);
    if (!client) {
        esp_err_t err = ncm_weapi_build(body, enc_out, &payload_len);
        if (err != ESP_OK) {
            return err;
        }
        payload = *enc_out;
    }

    /* 客户端 cookie 那一头有一千多字节, 放堆上(不在调用任务的栈上); 用完清零再释放 */
    char *cookie = client ? calloc(1, NCM_COOKIE_HDR_MAX) : NULL;
    if (client && cookie == NULL) {
        free(*enc_out);
        *enc_out = NULL;
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    if (client) {
        /* 明文 api: 照官方客户端的请求样式(见 client_cookie 的说明) */
        esp_http_client_set_header(http, "Content-Type",
                                   "application/x-www-form-urlencoded;charset=utf-8");
        esp_http_client_set_header(http, "User-Agent", NCM_UA_APP);
        client_cookie(cookie, NCM_COOKIE_HDR_MAX, req->cookie);
        if (cookie[0] != 0) esp_http_client_set_header(http, "Cookie", cookie);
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
    if (esp_http_client_open(http, payload_len) == ESP_OK) {
        *t_open = esp_timer_get_time();
        if (esp_http_client_write(http, payload, (int)payload_len) < 0) err = ESP_FAIL;
        *t_write = esp_timer_get_time();
    } else {
        err = ESP_FAIL;
        *t_open = *t_write = esp_timer_get_time();
    }
    if (cookie != NULL) {
        cube_wipe(cookie, strlen(cookie));
        free(cookie);
    }
    return err;
}

/* 响应的接收一半: 把响应体读进 *resp(malloc, NUL 结尾), *got 是字节数。
 *   clen >= 0: 带 Content-Length; clen < 0: chunked(按块读到 EOF, 缓冲按需扩到 resp_max)
 * 读到一半断了(超时 / 断线)必须按传输失败处理 —— 2026-11-28 板上实测: 歌单详情 n=100000 的响应读了几 MB
 * 后停住, 半截 JSON 交给解析器只会得到"看不懂", 还会被当成"换一种发法再试" */
static esp_err_t http_read_body(esp_http_client_handle_t http, int64_t clen, size_t resp_max,
                                const char *api_path, char **resp, size_t *got)
{
    *resp = NULL;
    *got = 0;
    if (clen + 1 > (int64_t)resp_max) {
        return ESP_ERR_INVALID_SIZE;               /* 响应体大得不对劲 */
    }
    bool truncated = false;
    size_t cap = clen > 0 ? (size_t)clen + 1 : NCM_RESP_INIT;
    char *buf = malloc(cap);
    if (buf == NULL) return ESP_ERR_NO_MEM;
    size_t n = 0;
    while (n < cap - 1) {
        int r = esp_http_client_read(http, buf + n, (int)(cap - 1 - n));
        if (r <= 0) break;
        n += (size_t)r;
        if (n == cap - 1 && clen < 0) {            /* chunked 扩容 */
            if (cap >= resp_max) {
                truncated = true;                  /* 撞上上限: 响应比预留的大 */
                break;
            }
            size_t ncap = cap * 2 > resp_max ? resp_max : cap * 2;
            char *nb = realloc(buf, ncap);
            if (nb == NULL) break;
            buf = nb;
            cap = ncap;
        }
    }
    buf[n] = 0;
    /* (网易云的响应不是带 Content-Length 就是 chunked; 两种这里都判得出来) */
    if (clen >= 0) {
        truncated = (n < (size_t)clen);
    } else {
        truncated = !esp_http_client_is_complete_data_received(http);
    }
    if (n == 0) {
        free(buf);
        return ESP_FAIL;
    }
    if (truncated) {
        if (clen >= 0) {
            ESP_LOGE(TAG, "POST %s: incomplete response: %u of %lld bytes", api_path, (unsigned)n,
                     (long long)clen);
        } else {
            ESP_LOGE(TAG, "POST %s: incomplete response: %u bytes, chunks not finished", api_path,
                     (unsigned)n);
        }
        free(buf);
        return ESP_ERR_INVALID_STATE;
    }
    *resp = buf;
    *got = n;
    return ESP_OK;
}

/* POST 一个接口(一个域名)。返回 NUL 结尾的响应体(malloc, 调用方 free)。HTTP 状态不是 200 按
 * ESP_ERR_INVALID_RESPONSE 处理。(2026-11-29 拆分: 这个函数原来是 170 行, 发送与接收两半挪到上面
 * 的 http_send / http_read_body; 这里的流程、计时点与日志文案和拆分前相同) */
static esp_err_t ncm_post_once(int hidx, const char *host, const char *api_path, const char *body,
                               ncm_transport_t t, const ncm_req_t *req, char **out_resp)
{
    const size_t resp_max = (req->resp_max != 0) ? req->resp_max : NCM_RESP_MAX;
    const int timeout_ms = (req->timeout_ms > 0) ? req->timeout_ms : NCM_TIMEOUT_MS;
    int64_t t0 = esp_timer_get_time();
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
        return ESP_FAIL;
    }

    int64_t t_open = 0, t_write = 0, t_hdr = 0;
    char *enc = NULL;
    esp_err_t err = http_send(http, body, t, req, &enc, &t_open, &t_write);
    free(enc);
    enc = NULL;

    char *resp = NULL;
    size_t got = 0;
    int status = 0;
    if (err == ESP_OK) {
        int64_t clen = esp_http_client_fetch_headers(http);
        t_hdr = esp_timer_get_time();
        status = esp_http_client_get_status_code(http);
        err = http_read_body(http, clen, resp_max, api_path, &resp, &got);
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
esp_err_t ncm_post(const char *api_path, const char *body, ncm_transport_t t,
                          const ncm_req_t *req, char **out_resp)
{
    int first = host_pref();
    esp_err_t err = ncm_post_once(first, ncm_hosts[first], api_path, body, t, req, out_resp);
    if (err == ESP_OK) return ESP_OK;
    int second = (first + 1) % NCM_HOSTS_N;
    esp_err_t err2 = ncm_post_once(second, ncm_hosts[second], api_path, body, t, req, out_resp);
    if (err2 == ESP_OK) {
        ESP_LOGW(TAG, "host %s unusable (%s); switching to %s", ncm_hosts[first], esp_err_to_name(err),
                 ncm_hosts[second]);
        host_pref_set(second);
        return ESP_OK;
    }
    /* 两条都不通: 回到首选, 吞吐记录也清掉(下次两边都算"没测过") */
    host_pref_set(0);
    host_stat_clear();
    return err2;
}
