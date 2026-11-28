/*
 * app_ncm.c —— 网易云音乐客户端实现(请求封装 + 取播放地址 + 二维码登录 + 账号信息)
 *
 * 搬自 esp-cube 工作区 app_ncm/app_ncm.c(2026-11-28): 去掉搜索(DESIGN.md §1.2 首版不做);
 * cookie 由常驻静态缓冲改为逐次传参(本组件不再持有登录凭据)。M2 加入登录三接口,
 * 响应的解析在 ncm_resp.c(纯 C, 宿主可测)。
 *
 * HTTP 口径:
 *   POST https://interface.music.163.com/weapi/<api>
 *   表单 = weapi(json); 头 = UA(Edge/Chrome) + Referer; 游客无需 cookie。
 *   - 取播放地址: esp-cube 2026-11 在旧 S31 核心板上真机验证(游客态)。
 *     播放地址剥离 query(vuutv 为网页端校验参数, 非 app 客户端携带会被 CDN 403)。
 *   - 登录三接口(unikey / client/login / account/get): 2026-11-28 用电脑匿名直连验证通过
 *     (tools/ncm_probe.py); 在【板子上】还没验证(DESIGN.md §5.2)——电脑通不等于板子通,
 *     扫码成功后的响应形态更要等用户扫码才知道。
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
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "ncm";

#define NCM_HOST        "interface.music.163.com"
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
#define DEV_ID_NVS_NS   "esp-pod"       /* 与 app_net 的 WiFi 凭据同一个命名空间, 不同的键 */
#define DEV_ID_NVS_KEY  "ncm_device_id"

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

/* 设备 id: 官方客户端装好后一直不变, 我们也第一次生成后存起来(不做就是每次开机一台"新设备") */
static const char *device_id(void)
{
    if (s_device_id[0] != 0) return s_device_id;
    nvs_handle_t h;
    esp_err_t err = nvs_open(DEV_ID_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        rand_hex(s_device_id, DEV_ID_CHARS);  /* 存不了就这次开机先凑合 */
        return s_device_id;
    }
    size_t len = sizeof(s_device_id) - 1;
    err = nvs_get_str(h, DEV_ID_NVS_KEY, s_device_id, &len);
    if (err == ESP_OK && len == DEV_ID_CHARS) {
        s_device_id[DEV_ID_CHARS] = 0;
    } else {
        rand_hex(s_device_id, DEV_ID_CHARS);
        if (nvs_set_str(h, DEV_ID_NVS_KEY, s_device_id) == ESP_OK) (void)nvs_commit(h);
    }
    nvs_close(h);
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
} ncm_req_t;

static void set_cookies_free(ncm_set_cookies_t *sc)
{
    for (int i = 0; i < sc->n; i++) {
        volatile char *v = sc->v[i];
        for (char *p = sc->v[i]; *p; p++) *v++ = 0;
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
static esp_err_t ncm_post(const char *api_path, const char *body, ncm_transport_t t,
                          const ncm_req_t *req, char **out_resp)
{
    const bool client = (t == NCM_T_PLAIN) && NCM_LOGIN_PLAIN;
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
    snprintf(url, sizeof(url), "https://" NCM_HOST "%s", api_path);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = NCM_TIMEOUT_MS,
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

    esp_err_t err = esp_http_client_open(http, payload_len);
    if (cookie != NULL) {
        volatile char *v = cookie;
        for (char *p = cookie; *p; p++) *v++ = 0;
        free(cookie);
    }
    if (err == ESP_OK) {
        int w = esp_http_client_write(http, payload, (int)payload_len);
        if (w < 0) {
            err = ESP_FAIL;
        }
    }
    free(enc);
    enc = NULL;

    char *resp = NULL;
    size_t got = 0;
    int status = 0;
    if (err == ESP_OK) {
        int64_t clen = esp_http_client_fetch_headers(http);
        status = esp_http_client_get_status_code(http);
        if (clen + 1 > NCM_RESP_MAX) {
            err = ESP_ERR_INVALID_SIZE;               /* 响应体大得不对劲 */
        } else {
            /* -1=chunked: 按块读到 EOF */
            size_t cap = clen > 0 ? (size_t)clen + 1 : NCM_RESP_INIT;
            resp = malloc(cap);
            if (resp != NULL) {
                while (got < cap - 1) {
                    int n = esp_http_client_read(http, resp + got, (int)(cap - 1 - got));
                    if (n <= 0) break;
                    got += (size_t)n;
                    if (got == cap - 1 && clen < 0) {   /* chunked 扩容 */
                        if (cap >= NCM_RESP_MAX) break;
                        size_t ncap = cap * 2 > NCM_RESP_MAX ? NCM_RESP_MAX : cap * 2;
                        char *nb = realloc(resp, ncap);
                        if (nb == NULL) break;
                        resp = nb;
                        cap = ncap;
                    }
                }
                resp[got] = 0;
            }
            if (resp == NULL) {
                err = ESP_ERR_NO_MEM;
            } else if (got == 0) {
                err = ESP_FAIL;
            }
        }
    }
    esp_http_client_cleanup(http);

    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "POST %s failed: %s (%d ms)", api_path, esp_err_to_name(err), ms);
        free(resp);
        return err;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "POST %s: http %d (%u bytes, %d ms)", api_path, status, (unsigned)got, ms);
        if (req->sc != NULL) ESP_LOGW(TAG, "  headers: %s", req->sc->sum);
        free(resp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "POST %s: %u bytes, %d ms", api_path, (unsigned)got, ms);
    if (req->sc != NULL) ESP_LOGI(TAG, "  headers: %s", req->sc->sum);
    *out_resp = resp;
    return ESP_OK;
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

esp_err_t app_ncm_get_url(uint64_t song_id, const char *cookie, char *out_url,
                          size_t out_len, int *out_br)
{
    if (song_id == 0 || out_url == NULL || out_len < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    out_url[0] = 0;

    char body[96];
    snprintf(body, sizeof(body),
             "{\"ids\":\"[%llu]\",\"br\":128000,\"csrf_token\":\"\"}",
             (unsigned long long)song_id);

    ncm_req_t req = { .cookie = cookie };
    char *resp = NULL;
    esp_err_t err = ncm_post("/weapi/song/enhance/player/url", body, NCM_T_WEAPI, &req, &resp);
    if (err != ESP_OK) {
        return err;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        ESP_LOGE(TAG, "url: json parse fail");
        return ESP_FAIL;
    }
    esp_err_t rc = ESP_FAIL;
    cJSON *d0 = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "data"), 0);
    const cJSON *code = cJSON_GetObjectItem(d0, "code");
    const cJSON *url = cJSON_GetObjectItem(d0, "url");
    const cJSON *br = cJSON_GetObjectItem(d0, "br");
    if (cJSON_IsNumber(code) && code->valueint == 200 &&
        cJSON_IsString(url) && url->valuestring != NULL) {
        /* 剥离 query: vuutv 为网页端校验参数, 非 app 客户端携带会被 CDN 403
         * (登录态实测), 游客剥离亦无害。注意: 带签名参数的完整地址绝不进日志 */
        char *q = strchr(url->valuestring, '?');
        size_t n = (q != NULL) ? (size_t)(q - url->valuestring)
                               : strlen(url->valuestring);
        if (n < out_len) {
            memcpy(out_url, url->valuestring, n);
            out_url[n] = 0;
            if (out_br != NULL && cJSON_IsNumber(br)) {
                *out_br = br->valueint;
            }
            rc = ESP_OK;
        } else {
            rc = ESP_ERR_INVALID_SIZE;
        }
    } else {
        ESP_LOGW(TAG, "url: song %llu not available (code=%d, 游客仅免费曲)",
                 (unsigned long long)song_id,
                 cJSON_IsNumber(code) ? code->valueint : -1);
    }
    cJSON_Delete(root);
    return rc;
}
