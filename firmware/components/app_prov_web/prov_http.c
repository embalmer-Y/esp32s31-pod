/*
 * prov_http.c —— 配网窗口的内置网页服务(接口见 prov_http.h; 2026-11-29 架构重构批次 E 从 prov_web.c 拆出)
 *
 * 四个地址: /(网页)、/api/scan(周边热点)、/api/status(试连进度)、/api/creds(提交 WiFi)。
 * 全部在 httpd 任务的栈上跑(内部 RAM, 8KB)。线程: 处理器之间都在同一个任务里, 不会并发;
 * 和 prov 任务 / WiFi 事件之间只经 host 交进来的那把锁碰判定逻辑与空闲计时。
 *
 * 验证状态(如实): 四个地址与提交链路 2026-11-28 由用户用手机实测通过(docs/开发台账.md 批次 M1-上板)。
 * 2026-11-29 拆分时把"提交 WiFi"的处理器分成四步(读请求 / 选热点 / 发起试连 / 等结果), 分支与拆分前相同;
 * **拆分之后这一条链路没有在板上跑过** —— 开发机没有无线网卡, 连不上设备的热点。
 *
 * 纪律: 请求体里有 WiFi 密码: 堆上收、解析完立即清掉; cJSON 里那一项释放前清零; 不进日志。
 */
#include "prov_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "cubecore.h"              /* cube_wipe */
#include "app_net.h"
#include "prov_page.h"

static const char *TAG = "prov";

#define PROV_AP_MAX       32          /* 列表最多列多少个热点 */
#define PROV_BODY_MAX     384         /* POST 请求体上限(密码最长 64, 名字最长 32×多字节) */
#define PROV_HTTPD_STACK  8192

static httpd_handle_t s_http;
/* 最近一次扫描结果(PSRAM 懒分配)与个数: 只在 httpd 任务里访问 */
static app_net_ap_t *s_aps;
static int s_ap_count;
static prov_http_host_t s_host;          /* 开窗时交进来的窗口状态(见 prov_http.h) */

/* ==================== 热点加密方式 ==================== */
static const char *sec_word(prov_sec_t s)
{
    switch (s) {
        case PROV_SEC_OPEN: return "open";
        case PROV_SEC_PSK:  return "psk";
        default:            return "unsupported";
    }
}

/* ==================== 事件 → 判定逻辑 ==================== */

/* ==================== HTTP ==================== */
/* httpd 任务栈水位: 只在创新低时打(8KB 是初值, 用它校准) */
static void log_httpd_stack(const char *where)
{
    static uint32_t lowest = 0xFFFFFFFFu;
    unsigned hwm = (unsigned)uxTaskGetStackHighWaterMark(NULL);
    if (hwm < lowest) {
        lowest = hwm;
        ESP_LOGI(TAG, "httpd task stack high-water %u bytes (new low, at %s)", hwm, where);
    }
}

static void touch(void)
{
    if (xSemaphoreTake(s_host.lock, 0) == pdTRUE) {
        (*s_host.idle_ms) = 0;
        xSemaphoreGive(s_host.lock);
    }
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

/* 一条统一的错误应答 */
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return httpd_resp_send_500(req);
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", text);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, status, json);
    free(json);
    return err;
}

/* cJSON 节点里的字符串用完清零(密码不该在堆上留到被别的分配覆盖) */
static void wipe_json_string(const cJSON *node)
{
    if (cJSON_IsString(node) && node->valuestring != NULL) {
        cube_wipe(node->valuestring, strlen(node->valuestring));
    }
}

static esp_err_t h_root(httpd_req_t *req)
{
    touch();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, prov_web_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return send_error(req, "404 Not Found", "not found");
}

static esp_err_t h_scan(httpd_req_t *req)
{
    touch();
    if (s_aps == NULL) {
        s_aps = heap_caps_calloc(PROV_AP_MAX, sizeof(app_net_ap_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_aps == NULL) return send_error(req, "503 Service Unavailable", "内存不足");
    }
    int n = app_net_scan(s_aps, PROV_AP_MAX);        /* 阻塞 2~3 秒 */
    if (n < 0) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name((esp_err_t)-n));
        return send_error(req, "503 Service Unavailable", "搜索 WiFi 失败, 请稍后重试");
    }
    s_ap_count = n;

    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) return httpd_resp_send_500(req);
    char show[33 * 3 + 1];
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_CreateObject();
        if (it == NULL) break;
        cJSON_AddStringToObject(it, "ssid", prov_sanitize_utf8(s_aps[i].ssid, strlen(s_aps[i].ssid),
                                                               show, sizeof(show)));
        cJSON_AddNumberToObject(it, "rssi", s_aps[i].rssi);
        cJSON_AddStringToObject(it, "sec", sec_word(prov_sec_from_auth(s_aps[i].auth)));
        cJSON_AddNumberToObject(it, "bars", prov_rssi_bars(s_aps[i].rssi));
        cJSON_AddItemToArray(arr, it);
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, "200 OK", json);
    free(json);
    log_httpd_stack("scan");
    return err;
}

static esp_err_t h_status(httpd_req_t *req)
{
    touch();
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return httpd_resp_send_500(req);
    char msg[96] = "";
    prov_state_t st = PROV_ST_STOPPED;
    if (xSemaphoreTake(s_host.lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        st = s_host.logic->state;
        if (st == PROV_ST_FAILED) {
            prov_fail_text(s_host.logic->fail_reason, s_host.logic->fail_timeout, msg, sizeof(msg));
        } else {
            snprintf(msg, sizeof(msg), "%s", prov_state_text(st));
        }
        xSemaphoreGive(s_host.lock);
    }
    cJSON_AddStringToObject(root, "state", prov_state_word(st));
    cJSON_AddStringToObject(root, "msg", msg);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return httpd_resp_send_500(req);
    esp_err_t err = send_json(req, "200 OK", json);
    free(json);
    return err;
}

/* ---- 提交 WiFi(/api/creds): 分四步, 主流程的分支与拆分前(2026-11-29 之前是一个 126 行的函数)相同 ---- */

/* 一次提交里要用的东西: 解析出来的 JSON(用完清掉里面的密码)、选中的热点、它的加密方式 */
typedef struct {
    cJSON        *j;                  /* 请求体解析出来的 JSON(用完删) */
    const cJSON  *jp;                 /* password 那一项(释放前清零) */
    const char   *pass;
    const char   *ssid;               /* 指向扫描结果里的原始字节, 或下面手输的名字 */
    prov_sec_t    sec;
    char          ssid_buf[33 * 4 + 1];   /* JSON 里的名字是 UTF-8, 最长 32 字节 */
} creds_t;

/* 用完就清: 栈上的热点名副本、堆上的密码、JSON。重复调用无害 */
static void creds_free(creds_t *c)
{
    c->ssid_buf[0] = 0;
    wipe_json_string(c->jp);
    cJSON_Delete(c->j);
    c->j = NULL;
    c->jp = NULL;
    c->pass = "";
    c->ssid = NULL;
}

/* ① 读请求体、解析 JSON。失败的两种情形都已经答复过 */
static esp_err_t creds_read(httpd_req_t *req, creds_t *c)
{
    memset(c, 0, sizeof(*c));
    if (req->content_len <= 0 || req->content_len > PROV_BODY_MAX) {
        return send_error(req, "400 Bad Request", "请求内容长度不对");
    }
    /* 请求体里有 WiFi 密码: 堆上收, 解析完立即清掉 */
    char *body = calloc(1, PROV_BODY_MAX + 1);
    if (body == NULL) return httpd_resp_send_500(req);
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            cube_wipe(body, PROV_BODY_MAX + 1);
            free(body);
            return ESP_FAIL;                          /* 连接断了: 没法回错误, 直接结束 */
        }
        got += (size_t)r;
    }
    body[got] = 0;
    c->j = cJSON_Parse(body);
    cube_wipe(body, PROV_BODY_MAX + 1);
    free(body);
    if (c->j == NULL) return send_error(req, "400 Bad Request", "请求内容不是合法的 JSON");
    c->jp = cJSON_GetObjectItemCaseSensitive(c->j, "password");
    c->pass = (cJSON_IsString(c->jp) && c->jp->valuestring != NULL) ? c->jp->valuestring : "";
    return ESP_OK;
}

/* ② 选热点(按扫描序号, 或手输名字)并校验 */
static prov_check_t creds_pick(creds_t *c)
{
    prov_check_t chk = PROV_OK;
    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(c->j, "ap");
    const cJSON *js = cJSON_GetObjectItemCaseSensitive(c->j, "ssid");
    if (cJSON_IsNumber(ja)) {
        int idx = ja->valueint;
        if (idx < 0 || idx >= s_ap_count) {
            chk = PROV_CHK_NO_SUCH_AP;
        } else {
            c->ssid = s_aps[idx].ssid;               /* 原始字节 */
            c->sec = prov_sec_from_auth(s_aps[idx].auth);
        }
    } else if (cJSON_IsString(js) && js->valuestring != NULL) {
        snprintf(c->ssid_buf, sizeof(c->ssid_buf), "%s", js->valuestring);
        chk = prov_check_ssid(c->ssid_buf);
        c->ssid = c->ssid_buf;
    } else {
        chk = PROV_CHK_NO_AP;
    }
    if (chk == PROV_OK) chk = prov_check_sec(c->sec);
    if (chk == PROV_OK) chk = prov_check_pass(c->sec, c->pass);
    return chk;
}

/* ③ 接受这次提交并发起试连。*accepted = 判定逻辑收下了(没收到 = 设备正忙)。
 * 发起失败时已经让判定逻辑回到"失败, 可重试" */
static void creds_launch(creds_t *c, bool *accepted, esp_err_t *terr)
{
    *accepted = false;
    *terr = ESP_OK;
    if (xSemaphoreTake(s_host.lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        /* 先把判定逻辑置为"试连中"(之后到来的结果才有人认领) */
        *accepted = prov_logic_can_submit(s_host.logic);
        if (*accepted) prov_logic_submit(s_host.logic);
        xSemaphoreGive(s_host.lock);
    }
    if (!*accepted) return;
    *terr = app_net_try_credentials(c->ssid, c->pass);
    if (*terr != ESP_OK) {
        if (xSemaphoreTake(s_host.lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            (void)prov_logic_result_disconnected(s_host.logic, 0);   /* 回到"失败, 可重试" */
            xSemaphoreGive(s_host.lock);
        }
    }
}

/* ④ 等结果(超时由 prov 任务的 tick 判定; 这里多等 3 秒余量) */
static void creds_wait(prov_state_t *st, char *msg, size_t cap)
{
    *st = PROV_ST_CONNECTING;
    msg[0] = 0;
    for (int waited = 0; waited < CONFIG_ESP_POD_PROV_CONNECT_TIMEOUT_MS + 3000; waited += 100) {
        if (xSemaphoreTake(s_host.lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            *st = s_host.logic->state;
            bool final = prov_logic_is_final(s_host.logic);
            if (final && *st == PROV_ST_FAILED) {
                prov_fail_text(s_host.logic->fail_reason, s_host.logic->fail_timeout, msg, cap);
            }
            xSemaphoreGive(s_host.lock);
            if (final) break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static esp_err_t h_creds(httpd_req_t *req)
{
    touch();
    creds_t c;
    esp_err_t r = creds_read(req, &c);                /* ① */
    if (r != ESP_OK) return r;
    prov_check_t chk = creds_pick(&c);                /* ② */
    if (chk != PROV_OK) {
        ESP_LOGI(TAG, "submit rejected: %s", prov_check_text(chk));
        r = send_error(req, "400 Bad Request", prov_check_text(chk));
        goto done;
    }
    bool accepted = false;                            /* ③ */
    esp_err_t terr = ESP_OK;
    creds_launch(&c, &accepted, &terr);
    creds_free(&c);                                   /* 发起连接之后密码就用不到了: 马上清掉 */
    if (!accepted) {
        r = send_error(req, "409 Conflict", "设备正忙, 请稍后再试");
        goto done;
    }
    if (terr != ESP_OK) {
        ESP_LOGW(TAG, "try failed: %s", esp_err_to_name(terr));
        r = send_error(req, "503 Service Unavailable", "设备没能发起连接, 请稍后重试");
        goto done;
    }
    {
        prov_state_t st;                              /* ④ */
        char msg[96];
        creds_wait(&st, msg, sizeof(msg));
        if (st == PROV_ST_SUCCESS) {
            /* 先把凭据存进 NVS, 再答复手机: 存不上就如实说(这次连上了, 但下次开机还得重新配)。
             * 2026-11-28 改: 原先是先答复"成功"再存, 结果那次存储返回了成功却没落盘, 手机上
             * 显示一切正常, 重启后凭据却没了(见 app_net.c 文件头) */
            esp_err_t cerr = app_net_commit_credentials();
            *s_host.stop_req = true;
            if (*s_host.task != NULL) xTaskNotifyGive(*s_host.task);
            log_httpd_stack("creds");
            if (cerr != ESP_OK) {
                ESP_LOGE(TAG, "connected, but saving credentials failed: %s", esp_err_to_name(cerr));
                r = send_error(req, "200 OK", "已连上, 但设备没能保存 WiFi 信息, 请重新配一次");
                goto done;
            }
            r = send_json(req, "200 OK", "{\"ok\":true}");
            goto done;
        }
        if (st != PROV_ST_FAILED) {
            ESP_LOGW(TAG, "no result within %d ms", CONFIG_ESP_POD_PROV_CONNECT_TIMEOUT_MS + 3000);
            r = send_error(req, "504 Gateway Timeout", "连接超时, 没有收到路由器的答复");
            goto done;
        }
        ESP_LOGI(TAG, "connect failed: %s", msg);
        r = send_error(req, "200 OK", msg);           /* 连接失败对 HTTP 是正常答复, 原因在 error 里 */
        log_httpd_stack("creds");
    }
done:
    creds_free(&c);
    return r;
}

/* ==================== 起停 ==================== */

esp_err_t prov_http_start(const prov_http_host_t *host, struct ifreq *if_name)
{
    s_host = *host;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = PROV_HTTPD_STACK;                /* 扫描 + JSON 解析 + 写 NVS */
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 8;
    cfg.send_wait_timeout = 4;
    /* 只在热点接口上提供服务: 这个接口能提交 WiFi 配置, 不该让别的网络里的人访问到 */
    if (if_name != NULL) cfg.if_name = if_name;      /* 只在 httpd_start 期间被引用 */
    esp_err_t err = httpd_start(&s_http, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/api/scan",   .method = HTTP_GET,  .handler = h_scan,   .user_ctx = NULL },
        { .uri = "/api/status", .method = HTTP_GET,  .handler = h_status, .user_ctx = NULL },
        { .uri = "/api/creds",  .method = HTTP_POST, .handler = h_creds,  .user_ctx = NULL },
        { .uri = "/",           .method = HTTP_GET,  .handler = h_root,   .user_ctx = NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_http, &uris[i]);
        if (err != ESP_OK) break;
    }
    if (err == ESP_OK) err = httpd_register_err_handler(s_http, HTTPD_404_NOT_FOUND, h_404);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd handlers: %s", esp_err_to_name(err));
        prov_http_stop();
        return err;
    }
    return ESP_OK;
}

void prov_http_stop(void)
{
    if (s_http != NULL) {
        httpd_stop(s_http);                           /* 等 httpd 任务退出 */
        s_http = NULL;
    }
}
