/*
 * cli_net.c —— 控制台命令: 配网、页面、网络、扫描、登录态(约定见 cli_internal.h)
 *
 * 函数体 2026-11-29 从 cli.c 原样搬来(架构重构批次 F), 两处例外:
 *  - 处理函数的签名统一成 void f(char *arg), 不带参数的在开头 (void)arg;
 *  - 下载测速(`net get` 与 `ncm speed`)原来各写了一遍建连 / 收头 / 读体的计时, 合成 cli_dl_run 一份测量。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"             /* net diag: DNS 计时 */
#include "lwip/sockets.h"           /* net diag: TCP 连接计时 */
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"          /* scan: 扫描结果缓冲放 PSRAM */
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

#include "app_net.h"
#include "app_prov_web.h"
#include "app_ncm.h"          /* 登录接口: app_ncm_login_transport */
#include "app_session.h"
#include "shell.h"           /* shell_debug_page / shell_prov_window */

#include "cli_internal.h"

/* ==================== 配网 / 页面 ==================== */

static void cmd_prov(char *arg)
{
    if (arg != NULL && strcmp(arg, "start") == 0) {
        /* 手动开窗: 已有凭据时带空闲超时(退路是原来的凭据), 否则一直开 */
        esp_err_t err = app_prov_web_start(app_net_has_credentials());
        printf("  prov start: %s\n", esp_err_to_name(err));
    } else if (arg != NULL && strcmp(arg, "stop") == 0) {
        printf("  prov stop: %s(由配网任务执行, 稍后生效)\n", esp_err_to_name(app_prov_web_stop()));
    } else if (!app_prov_web_active()) {
        printf("  prov: 窗口没开(flow 记录: %s) | 用法: prov [start|stop]\n",
               shell_prov_window() ? "开着" : "关着");
    } else {
        app_prov_web_ap_t ap;
        bool have = app_prov_web_ap_info(&ap);
        printf("  prov: 窗口开着, 状态 %s | 热点 \"%s\" 密码 %s | %s\n",
               app_prov_web_state_word(), have ? ap.ssid : "?", have ? ap.password : "?",
               app_prov_web_url());
    }
}

static void cmd_page(char *arg)
{
    if (arg == NULL) {
        printf("  用法: page <touch|prov|net|login|home|auto>\n");
        return;
    }
    printf("  page %s: %s\n", arg, esp_err_to_name(shell_debug_page(arg)));
}

/* ==================== 网络 ==================== */

/* 网络分段计时: DNS 解析、TCP 连接(不带 TLS), 各 3 次。排查"请求时快时慢"时先看这两段,
 * 再对照 ncm 请求日志里的分阶段耗时(open 里含 DNS + TCP + TLS)。不带任何登录信息 */
static void net_diag(const char *host)
{
    for (int i = 1; i <= 3; i++) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
        struct addrinfo *res = NULL;
        int64_t t0 = esp_timer_get_time();
        int rc = getaddrinfo(host, NULL, &hints, &res);
        int dns_ms = (int)((esp_timer_get_time() - t0) / 1000);
        if (rc != 0 || res == NULL) {
            printf("  net diag %d: dns \"%s\" 失败(rc %d, %d ms)\n", i, host, rc, dns_ms);
            continue;
        }
        char ip[16] = "?";
        inet_ntop(AF_INET, &((const struct sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof(ip));
        freeaddrinfo(res);

        t0 = esp_timer_get_time();
        const char *res_text = "socket 失败";
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd >= 0) {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(443) };
            inet_pton(AF_INET, ip, &sa.sin_addr);
            int c = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
            res_text = (c == 0) ? "连上" : ((errno == EINPROGRESS) ? "等" : "connect 报错");
            if (c != 0 && errno == EINPROGRESS) {
                fd_set wf;
                FD_ZERO(&wf);
                FD_SET(fd, &wf);
                struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
                int soerr = -1;
                socklen_t sl = sizeof(soerr);
                if (select(fd + 1, NULL, &wf, NULL, &tv) > 0 &&
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                    res_text = "连上";
                } else {
                    res_text = "5 秒内没连上";
                }
            } else if (c != 0) {
                res_text = "connect 报错";
            }
            close(fd);
        }
        printf("  net diag %d: dns %d ms → %s | tcp :443 %s, %d ms\n", i, dns_ms, ip, res_text,
               (int)((esp_timer_get_time() - t0) / 1000));
    }
}

/* 下载一个地址, 分阶段计时(测量部分与 `ncm speed` 共用, 说明见 cli_internal.h) */
void cli_dl_run(const char *url, const cli_dl_cfg_t *cfg, cli_dl_t *out)
{
    memset(out, 0, sizeof(*out));
    esp_http_client_config_t hc = {
        .url = url,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = cfg->rx_buf,
        .buffer_size_tx = cfg->tx_buf,          /* 0 = 库的默认值 */
    };
    int64_t t_enter = esp_timer_get_time();
    esp_http_client_handle_t h = esp_http_client_init(&hc);
    if (h == NULL) {
        out->init_failed = true;
        out->err = ESP_FAIL;
        return;
    }
    if (cfg->range != NULL) esp_http_client_set_header(h, "Range", cfg->range);
    int64_t t_ready = esp_timer_get_time();      /* 建连的计时起点(上限从这儿算起) */
    out->err = esp_http_client_open(h, 0);
    int64_t t_opened = esp_timer_get_time();
    if (out->err == ESP_OK) {
        (void)esp_http_client_fetch_headers(h);
        out->status = esp_http_client_get_status_code(h);
    }
    int64_t t_hdr = esp_timer_get_time();
    char *buf = malloc(cfg->chunk);
    while (out->err == ESP_OK && buf != NULL) {
        if (cfg->limit != 0 && out->got >= cfg->limit) {
            out->limit_hit = true;
            break;
        }
        if (cfg->limit_ms != 0 && (int)((esp_timer_get_time() - t_ready) / 1000) >= cfg->limit_ms) break;
        int n = esp_http_client_read(h, buf, (int)cfg->chunk);
        if (n <= 0) break;
        out->got += (size_t)n;
    }
    free(buf);
    int64_t t_body = esp_timer_get_time();
    out->complete = esp_http_client_is_complete_data_received(h);
    esp_http_client_cleanup(h);
    int64_t t_done = esp_timer_get_time();

#define MS(a, b) (int)(((b) - (a)) / 1000)
    out->open_ms = MS(t_enter, t_opened);
    out->hdr_ms = MS(t_opened, t_hdr);
    out->body_ms = MS(t_hdr, t_body);
    out->conn_ms = MS(t_ready, t_hdr);
    out->read_ms = MS(t_hdr, t_done);
    out->total_ms = MS(t_ready, t_done);
#undef MS
}

/* 下载一个地址, 分阶段计时(建连 / 响应头 / 响应体)。只丢掉内容, 不存不打。排查下载吞吐:
 * 2026-11-28 板上实测网易云接口的响应体只有几 KB/s, 用它和别的站点对比 */
static void net_get(const char *url)
{
    static const cli_dl_cfg_t CFG = { .rx_buf = 2048, .tx_buf = 1024, .chunk = 4096 };
    cli_dl_t d;
    cli_dl_run(url, &CFG, &d);
    if (d.init_failed) {
        printf("  net get: init 失败\n");
        return;
    }
    printf("  net get %s\n", url);
    printf("    %s | http %d | open %d ms | headers %d ms | body %u bytes, %d ms (%d KB/s)%s\n",
           esp_err_to_name(d.err), d.status, d.open_ms, d.hdr_ms, (unsigned)d.got,
           d.body_ms, d.body_ms > 0 ? (int)((uint64_t)d.got * 1000 / 1024 / (unsigned)d.body_ms) : 0,
           d.complete ? "" : " | 没收全");
}

static void cmd_net(char *arg)
{
    if (arg != NULL && strncmp(arg, "get ", 4) == 0) {
        net_get(arg + 4);
        return;
    }
    if (arg != NULL && strncmp(arg, "diag", 4) == 0) {
        net_diag((arg[4] == ' ' && arg[5] != 0) ? arg + 5 : "interface.music.163.com");
        return;
    }
    if (arg != NULL && strcmp(arg, "forget") == 0) {
        printf("  net forget: %s\n", esp_err_to_name(app_net_forget_credentials()));
        return;
    }
    if (arg != NULL && strcmp(arg, "dummy") == 0) {
        printf("  net dummy: %s(存了一组假凭据 esp-pod-test; 重启后用 net 核对, 验完 net forget)\n",
               esp_err_to_name(app_net_save_dummy_credentials()));
        return;
    }
    app_net_link_t l;
    bool up = app_net_link_info(&l);
    char rssi[8];
    if (l.rssi == 127) snprintf(rssi, sizeof(rssi), "?");
    else snprintf(rssi, sizeof(rssi), "%d", (int)l.rssi);
    printf("  net: %s | NVS 凭据 %s | 热点 \"%s\" 信号 %s dBm | IP %s\n",
           up ? "已联网" : (app_net_has_credentials() ? "有凭据, 未连上" : "无凭据"),
           app_net_has_credentials() ? "有" : "无",
           l.ssid[0] ? l.ssid : "-", rssi, l.ip[0] ? l.ip : "-");
}

/* ==================== 扫描 ==================== */

static const char *auth_name(uint8_t a)
{
    switch (a) {
        case 0:  return "open";
        case 1:  return "wep";
        case 2:  return "wpa";
        case 3:  return "wpa2";
        case 4:  return "wpa/wpa2";
        case 5:  return "wpa2-ent";
        case 6:  return "wpa3";
        case 7:  return "wpa2/wpa3";
        case 8:  return "wapi";
        case 9:  return "owe";
        default: return "?";
    }
}

/* 配网窗口里的扫描(手机网页打开后第一个调用的就是它): 不用手机也能验证"开着热点时 STA
 * 扫描"这条路。只打条数/加密方式/信号/信道, 不打热点名 */
static void cmd_scan(char *arg)
{
    (void)arg;
    enum { MAX = 32 };
    app_net_ap_t *aps = heap_caps_calloc(MAX, sizeof(app_net_ap_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (aps == NULL) {
        printf("  scan: 内存不足\n");
        return;
    }
    int64_t t0 = esp_timer_get_time();
    int n = app_net_scan(aps, MAX);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (n < 0) {
        printf("  scan: 失败 %s (%d ms)\n", esp_err_to_name((esp_err_t)-n), ms);
    } else {
        printf("  scan: %d 个热点 (%d ms)", n, ms);
        for (int i = 0; i < n && i < MAX; i++) {
            printf("\n   %2d %-10s %4d dBm  ch %2u  名长 %u", i + 1, auth_name(aps[i].auth),
                   (int)aps[i].rssi, (unsigned)aps[i].channel, (unsigned)strlen(aps[i].ssid));
        }
        printf("\n");
    }
    free(aps);
    printf("  (cli 栈高水位 %u bytes)\n", (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

/* ==================== 登录态(M2) ==================== */

static void cmd_login(char *arg)
{
    if (arg != NULL && strcmp(arg, "refresh") == 0) {
        app_session_refresh_qr();
        printf("  login refresh: 已请求(由登录态任务执行)\n");
        return;
    }
    if (arg != NULL && strcmp(arg, "logout") == 0) {
        app_session_logout();
        printf("  login logout: 已请求(由登录态任务执行)\n");
        return;
    }
    char msg[48];
    app_session_state_text(msg, sizeof(msg));
    const uint8_t *qr = NULL;
    uint8_t qrn = 0;
    app_session_qr(&qr, &qrn);
    unsigned hw = app_session_stack_high_water();
    char hwtext[24];
    if (hw == 0xFFFFFFFFu) snprintf(hwtext, sizeof(hwtext), "还没动过");
    else snprintf(hwtext, sizeof(hwtext), "%u bytes", hw);
    printf("  login: 状态 %s | %s\n", app_session_state_word(), msg);
    printf("  login: 已登录 %s | 存储里%s登录态(版本 %d) | credstore %s | 接口走 %s\n",
           app_session_logged_in() ? "是" : "否", app_session_has_cookie() ? "有" : "没有",
           app_session_cookie_version(), app_session_store_ready() ? "就绪" : "未就绪",
           app_ncm_login_transport());
    printf("  login: 昵称 \"%s\" uid %llu | 二维码 %s | 任务栈高水位 %s\n",
           app_session_nickname(), (unsigned long long)app_session_uid(),
           qr != NULL ? "已生成" : "无", hwtext);
    if (arg != NULL) printf("  用法: login [refresh|logout]\n");
}

/* ==================== 命令表 ==================== */

const cli_cmd_t cli_net_cmds[] = {
    CLI_CMD("prov", "[start|stop]", "配网窗口(不带参数: 状态; start 开; stop 关)", cmd_prov),
    CLI_CMD("page", "<touch|prov|net|login|home|auto>",
            "调试: 强制显示某一页(auto = 交还自动流程)", cmd_page),
    CLI_CMD("net", "[forget|dummy|diag [主机]|get <http地址>]",
            "WiFi 链路与凭据有无" CLI_CONT
            "| forget 忘掉已存的 WiFi | dummy 存假凭据(自检用)" CLI_CONT
            "| diag 网络分段计时(DNS / TCP 连接, 各 3 次; 默认测网易云接口的域名)" CLI_CONT
            "| get <http地址> 下载测速(分阶段计时, 只丢不存; 12 秒超时)", cmd_net),
    CLI_CMD("scan", NULL, "扫描周边 WiFi(不打热点名)", cmd_scan),
    CLI_CMD("login", "[refresh|logout]",
            "网易云登录态(不带参数: 状态; refresh 刷新二维码; logout 退出登录)", cmd_login),
    CLI_END
};
