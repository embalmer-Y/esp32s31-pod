/*
 * ncm_login_api.c —— 网易云的登录接口: 取二维码 key、查扫码状态、账号信息、登录刷新
 * (2026-11-29 架构重构批次 C 从 app_ncm.c 拆出; 公开接口在 app_ncm.h)
 *
 * 验证状态(如实): 2026-11-28 板上实测走通(用户扫了五次码; 默认发法 = 明文 api + 官方客户端请求样式,
 * weapi 版被风控拒绝), 见 docs/开发台账.md 批次 M2-上板。"新 cookie 罐的四步确认"里后几种形态
 * (MUSIC_R_U)够不够, 没有验证过。
 *
 * 纪律: 不打 cookie 的值、不打二维码 key(扫过码之前它等于一张还没签名的登录票)。
 * 请求怎么发在 ncm_http.c; 响应怎么解析在 ncm_resp.c。
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "cJSON.h"

#include "app_ncm.h"
#include "ncm_http.h"

static const char *TAG = "ncm";

/* 登录接口的路径(发法开关 NCM_LOGIN_PLAIN 在 ncm_http.h, 那里记了为什么默认走明文 api) */
#if defined(CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API) && CONFIG_ESP_POD_NCM_LOGIN_PLAIN_API
#define NCM_PATH_UNIKEY   "/api/login/qrcode/unikey"
#define NCM_PATH_QR_POLL  "/api/login/qrcode/client/login"
#define NCM_PATH_ACCOUNT  "/api/nuser/account/get"
#define NCM_PATH_REFRESH  "/api/login/token/refresh"
/* 备用的 weapi 发法(登录刷新、账号信息: 明文那种不行时再试这种) */
#define NCM_PATH_ACCOUNT_W "/weapi/w/nuser/account/get"
#define NCM_PATH_REFRESH_W "/weapi/login/token/refresh"
#else
#define NCM_PATH_UNIKEY   "/weapi/login/qrcode/unikey"
#define NCM_PATH_QR_POLL  "/weapi/login/qrcode/client/login"
#define NCM_PATH_ACCOUNT  "/weapi/w/nuser/account/get"
#define NCM_PATH_REFRESH  "/weapi/login/token/refresh"
#define NCM_PATH_ACCOUNT_W NCM_PATH_ACCOUNT
#define NCM_PATH_REFRESH_W NCM_PATH_REFRESH
#endif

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
    ncm_set_cookies_free(&sc);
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
        ncm_resp_url_encode(enc, sizeof(enc), key);
        snprintf(body, sizeof(body), "key=%s&type=3", enc);
        err = ncm_post(NCM_PATH_QR_POLL, body, NCM_T_PLAIN, &req, &resp);
    } else {
        char *body = qr_poll_body(key);
        if (body == NULL) return ESP_ERR_NO_MEM;
        err = ncm_post(NCM_PATH_QR_POLL, body, NCM_T_WEAPI, &req, &resp);
        free(body);
    }
    if (err != ESP_OK) {
        ncm_set_cookies_free(&sc);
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
    ncm_set_cookies_free(&sc);
    ESP_LOGI(TAG, "qr poll: code %d%s%s", code, *out_code == NCM_QR_AUTHED ? ", cookie " : "",
             *out_code == NCM_QR_AUTHED ? (out_cookie != NULL && out_cookie[0] != 0 ? "ok" : "MISSING") : "");
    return ESP_OK;
}

/* weapi 请求体的 csrf_token: 取罐里的 __csrf(登录后服务器会给, 两者要对得上); 没有就留空 */
static void weapi_body(char *out, size_t cap, const char *cookie)
{
    char csrf[64] = "";
    (void)ncm_resp_csrf_token(cookie, csrf, sizeof(csrf));
    snprintf(out, cap, "{\"csrf_token\":\"%s\"}", csrf);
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
    ncm_set_cookies_free(&sc);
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
        ncm_set_cookies_free(&sc);
        return err;
    }
    ncm_qr_detail_t d;
    ncm_resp_qr_detail(resp, &d);              /* 顺便取 message */
    int code = ncm_resp_code(resp, 0);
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
    ncm_set_cookies_free(&sc);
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
