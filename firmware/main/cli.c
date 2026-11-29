/*
 * cli.c —— USB 控制台命令行(L5 排障入口)
 *
 * 搬自 esp-cube main/cli.c(2026-11-28), 大幅裁剪: 只留 M0 骨架的排障命令。输入通道只保留
 * USB-Serial/JTAG —— Pod 只引出 USB, 没有 UART 排针, 这是唯一的命令输入口(控制台 TX
 * 保持 esp_stdio 默认直写路径, 不装 UART 驱动: esp-cube 实测 uart_vfs_dev_use_driver
 * 在 IDF6 控制台上会 vfprintf 递归爆栈)。
 *
 * 命令一览以 `help` 的输出为准(分发在文件末尾的 handle_line; 这里不再抄一份 —— 2026-11-29 之前
 * 这里维护过一份, 已经和 help 漂移: 漏了 ncm / play / shot / utree / rec / pgrab / tap / drag / net diag)。
 *
 * 纪律: 任何命令不得输出 cookie、WiFi 密码、带签名参数的播放地址。
 */
#include "cli.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"              /* sdprobe: 读 TF 卡引脚电平 */
#include "driver/usb_serial_jtag.h"
#include "lwip/netdb.h"             /* net diag: DNS 计时 */
#include "lwip/sockets.h"           /* net diag: TCP 连接计时 */
#include <fcntl.h>
#include <sys/select.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_system.h"
#include "esp_http_client.h"          /* net get: 下载测速 */
#include "esp_crt_bundle.h"
#include "esp_lvgl_port.h"            /* 截屏: lvgl_port_lock */
#include "lvgl.h"                   /* 截屏: lv_snapshot_take(需要 CONFIG_LV_USE_SNAPSHOT) */

#include "cube_tasks.h"
#include "cubecore.h"            /* CUBE_KEY_BOTTOM */
#include "pod_events.h"
#include "board_pins.h"          /* BOARD_DAC_IDLE_PD_MS */
#include "sdkconfig.h"
#include "drv_touch.h"           /* drv_touch_sample_t */
#include "drv_board.h"
#include "drv_audio.h"
#include "audio_mixer.h"
#include "app_board.h"
#include "app_storage.h"
#include "ui_model.h"
#include "ui_port_esp.h"           /* ui_port_screen_off: 熄屏状态 */
#include "mem_budget.h"
#include "display_debug.h"
#include "audio_test.h"
#include "app_net.h"
#include "app_prov_web.h"
#include "app_ncm.h"          /* 登录接口: app_ncm_login_transport */
#include "ncm_library.h"       /* 歌单服务: 歌单快照、取地址、排障命令 */
#include "app_player.h"
#include "app_session.h"
#include "flow.h"

static const char *TAG = "cli";

#define CLI_LINE_MAX    160

/* ==================== 内存 ==================== */

static void cmd_tasks(void)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *st = heap_caps_malloc((size_t)n * sizeof(TaskStatus_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (st == NULL) {
        printf("  tasks: 内存不足\n");
        return;
    }
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t got = uxTaskGetSystemState(st, n, &total);
    static const char *const state_name[] = { "RUN", "RDY", "BLK", "SUS", "DEL" };
    printf("  任务            状态 优先级  栈高水位(B)  栈位置\n");
    for (UBaseType_t i = 0; i < got; i++) {
        unsigned hwm = (unsigned)uxTaskGetStackHighWaterMark(st[i].xHandle);
        /* 栈在哪块内存: 写闪存(NVS)的任务栈必须在内部 RAM —— 闪存操作期间 PSRAM 不可访问。
         * IDF 6.1 的 pvPortMalloc 只从内部 RAM 分配, 所以 xTaskCreate 的栈在内部 RAM
         * (2026-11-28 上板实测); 要把栈放 PSRAM 只能用 xTaskCreateWithCaps/静态缓冲 */
        const void *sp = xTaskGetStackStart(st[i].xHandle);
        const char *where = esp_ptr_internal(sp) ? "内部" : (esp_ptr_external_ram(sp) ? "PSRAM" : "?");
        printf("  %-16s %-4s %3u    %-11u %s\n", st[i].pcTaskName,
               st[i].eCurrentState < 5 ? state_name[st[i].eCurrentState] : "?",
               (unsigned)st[i].uxCurrentPriority, hwm, where);
    }
    free(st);
    /* 普通 malloc 的落点(受 SPIRAM_MALLOC_ALWAYSINTERNAL 影响, 与任务栈不是一回事) */
    void *m1 = malloc(64);
    void *m2 = malloc(8192);
    printf("  普通 malloc 的落点: 64B → %s, 8KB → %s\n",
           m1 == NULL ? "失败" : (esp_ptr_internal(m1) ? "内部" : "PSRAM"),
           m2 == NULL ? "失败" : (esp_ptr_internal(m2) ? "内部" : "PSRAM"));
    free(m1);
    free(m2);
#else
    printf("  tasks: 需要 CONFIG_FREERTOS_USE_TRACE_FACILITY=y\n");
#endif
}

/* ==================== 板级外设 ==================== */

static void cmd_batt(void)
{
    drv_board_batt_t b;
    esp_err_t err = drv_board_pmu_read(&b);
    if (err != ESP_OK) {
        printf("  batt: %s\n", esp_err_to_name(err));
        return;
    }
    static const char *const dir[] = { "standby", "charge", "discharge" };
    char pct[6];
    if (b.percent == 0xFF) {
        snprintf(pct, sizeof(pct), "?");        /* 电量计读数无效: 看电压 */
    } else {
        snprintf(pct, sizeof(pct), "%u", b.percent);
    }
    /* chg: 0 涓流 1 预充 2 恒流 3 恒压 4 完成 5 未充电 */
    printf("  batt: %s%% vbat=%umV | vbus=%s %umV | chg=%u dir=%s bat_present=%d\n",
           pct, b.vbat_mv, b.vbus_good ? "good" : "none", b.vbus_mv, b.chg,
           dir[b.bat_dir < 3 ? b.bat_dir : 0], b.bat_present);
}

static void cmd_rtc(void)
{
    char rtc_s[40] = "(unavailable)";
    bool valid = false;
    struct tm tm_rtc;
    esp_err_t err = drv_board_rtc_read(&tm_rtc, &valid);
    if (err == ESP_OK) {
        strftime(rtc_s, sizeof(rtc_s), "%Y-%m-%d %H:%M:%S", &tm_rtc);
    } else {
        snprintf(rtc_s, sizeof(rtc_s), "(%s)", esp_err_to_name(err));
    }
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char sys_s[40];
    strftime(sys_s, sizeof(sys_s), "%Y-%m-%d %H:%M:%S", &tm_now);
    static const char *const src[] = { "none", "kept-across-reset", "adopted-from-rtc" };
    int s = app_board_time_source();
    printf("  rtc: %s valid=%d | system: %s (%lld) tz=%s synced=%d source=%s\n",
           rtc_s, valid, sys_s, (long long)(int64_t)now, getenv("TZ") ? getenv("TZ") : "?",
           app_board_time_synced(), src[s >= 0 && s < 3 ? s : 0]);
}

static void cmd_rtcset(char *arg)
{
    char *end = NULL;
    long long u = arg != NULL ? strtoll(arg, &end, 10) : 0;
    if (arg == NULL || end == arg || *end != 0) {
        printf("  用法: rtcset <unix秒>(设系统时钟并回写 RTC, 断网校时用; 取值如 date +%%s)\n");
        return;
    }
    esp_err_t err = app_board_set_time((int64_t)u);
    printf("  rtcset %lld: %s\n", u, esp_err_to_name(err));
    if (err == ESP_OK) cmd_rtc();
}

static void cmd_key(char *arg)
{
    if (arg == NULL) {
        printf("  key: bottom raw=%d stable_down=%d screen=%s(电源键只有短/长按事件, 无按住态; 按键时看 KEY 日志行)\n",
               drv_board_btn_pressed(), app_board_key_down(CUBE_KEY_BOTTOM),
               ui_port_screen_off() ? "off" : "on");
        return;
    }
    /* 模拟: 发与板级监测同一个 CUBE_EVT_KEY, 之后走的是与真按键完全相同的语义(main/keys.c)。
     * 手指能按到的只有硬件那一段(消抖、电源管理芯片的中断), 这一段只能人手验证 */
    bool power, hold;
    if (strcmp(arg, "sim power click") == 0)       { power = true;  hold = false; }
    else if (strcmp(arg, "sim power long") == 0)   { power = true;  hold = true;  }
    else if (strcmp(arg, "sim bottom click") == 0) { power = false; hold = false; }
    else if (strcmp(arg, "sim bottom long") == 0)  { power = false; hold = true;  }
    else {
        printf("  用法: key sim <power|bottom> <click|long>\n");
        return;
    }
    printf("  KEY %s %s (simulated)\n", power ? "power" : "bottom", hold ? "long-press" : "click");
    cube_key_evt_t e = {
        .key = power ? CUBE_KEY_POWER : CUBE_KEY_BOTTOM,
        .act = hold ? CUBE_KEY_LONG_PRESS : CUBE_KEY_CLICK,
    };
    esp_err_t err = cube_event_publish(CUBE_EVT_KEY, &e, sizeof(e));
    if (err != ESP_OK) printf("  key sim: %s\n", esp_err_to_name(err));
    printf("  现在: vol=%d%% screen=%s\n", audio_mixer_get_master_volume(),
           ui_port_screen_off() ? "off" : "on");
}

/* ==================== 触摸 ==================== */

static void cmd_tp(void)
{
    drv_touch_sample_t s;
    esp_err_t err = ui_port_touch_sample(&s);
    if (err != ESP_OK) {
        printf("  tp: %s(触摸未启动? 看开机日志 cst820 up)\n", esp_err_to_name(err));
        return;
    }
    printf("  tp: %s raw=(%u,%u) screen=(%u,%u) points=%u | 累计读失败 %u\n",
           s.pressed ? "按下" : "松开", (unsigned)s.raw_x, (unsigned)s.raw_y,
           (unsigned)s.x, (unsigned)s.y, (unsigned)s.points,
           (unsigned)ui_port_touch_fail_count());
}

static void cmd_tplog(char *arg)
{
    if (arg == NULL || (strcmp(arg, "0") != 0 && strcmp(arg, "1") != 0)) {
        printf("  用法: tplog <0|1>  触摸按下/松开日志(当前: %s)\n",
               ui_port_touch_log_enabled() ? "开" : "关");
    } else {
        ui_port_touch_log(arg[0] == '1');
        printf("  tplog: %s\n", arg[0] == '1' ? "on" : "off");
    }
}

/* ==================== 音频 ==================== */

static void cmd_tone(char *arg)
{
    int hz = 440, ms = 2000, vol = 30, fade_at = -1, fade_ms = 0;
    char a[16] = "", b[16] = "", c[16] = "", d[16] = "", e[16] = "", f[16] = "";
    int n = arg != NULL ? sscanf(arg, "%15s %15s %15s %15s %15s %15s", a, b, c, d, e, f) : 0;
    if (n >= 1) hz = atoi(a);
    if (n >= 2) ms = atoi(b);
    if (n >= 3) vol = atoi(c);
    if (n >= 6 && strcmp(d, "fade") == 0) {         /* tone 440 4000 30 fade 2000 150: 放到第 2000ms 时淡出 150ms 后停 */
        fade_at = atoi(e);
        fade_ms = atoi(f);
    }
    if (hz <= 0 || ms <= 0 || vol < 0) {
        printf("  用法: tone [Hz 20-8000] [ms 50-10000] [音量%% 0-100](默认 440 2000 30)\n");
        printf("        tone <Hz> <ms> <音量> fade <第几毫秒> <淡出毫秒>   放到那一毫秒时让混音器把这个音淡出后停(核对\"让声音停下来\"的淡出)\n");
        return;
    }
    printf("  tone: %dHz %dms vol=%d%%%s —— 请戴耳机听\n", hz, ms, vol,
           fade_at >= 0 ? "(放到指定处淡出)" : "");
    fflush(stdout);
    esp_err_t err = audio_test_tone_fade(hz, ms, vol, fade_at, fade_ms);
    printf("  tone: %s\n", esp_err_to_name(err));
}

static void cmd_audio(void)
{
    drv_audio_state_t st;
    drv_audio_get_state(&st);
    printf("  audio: driver ready=%d hp_on=%d dac_sleeping=%d state=%s | mixer vol=%d%%\n",
           st.ready, st.hp_on, st.dac_sleeping, st.dac_state,
           audio_mixer_get_master_volume());
    printf("  (dac_idle_power_down=%dms; 排查不出声: 先看 `dac`, 再看日志有无 \"DAC wake\"; "
           "仍不行把 Kconfig ESP_POD_DAC_IDLE_PD_MS 设 0 重编)\n",
           (int)BOARD_DAC_IDLE_PD_MS);
}

static void cmd_vol(char *arg)
{
    if (arg == NULL || arg[0] == 0) {
        printf("  当前音量: %d%%  用法: vol <0-100>\n", audio_mixer_get_master_volume());
        return;
    }
    int pct = atoi(arg);
    pct = cube_clamp(pct, 0, 100);
    ui_ctl_set_volume(pct);           /* 与按键同一条路: 生效 + 存盘 + 弹音量提示 */
    printf("  vol: %d%%\n", pct);
}

static void cmd_bl(char *arg)
{
    char *end = NULL;
    long pct = arg != NULL ? strtol(arg, &end, 10) : -1;
    if (arg == NULL || end == arg || *end != 0 || pct < 0 || pct > 100) {
        printf("  用法: bl <0-100>(当前 %d)\n", ui_model()->brightness);
        return;
    }
    ui_ctl_set_brightness((int)pct);
    printf("  bl %ld: %s\n", pct, ui_model()->brightness == (int)pct ? "ok" : "failed");
}

/* ==================== SD 卡 ==================== */

static void cmd_ls(char *arg)
{
    char dir[192];
    snprintf(dir, sizeof(dir), "%s", (arg != NULL && arg[0] != 0) ? arg : "/sdcard");
    DIR *d = opendir(dir);
    if (d == NULL) {
        printf("  ls %s: 打不开(errno %d; 卡挂载了吗?)\n", dir, errno);
        return;
    }
    printf("  %s:\n", dir);
    char path[256];
    struct stat st;
    int files = 0, dirs = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
        if (e->d_type == DT_DIR) {
            dirs++;
            printf("    %-36s <DIR>\n", e->d_name);
        } else {
            files++;
            uint32_t kb = stat(path, &st) == 0 ? (uint32_t)(st.st_size / 1024) : 0;
            printf("    %-36s %lu KB\n", e->d_name, (unsigned long)kb);
        }
    }
    closedir(d);
    printf("  (%d 个文件, %d 个目录)\n", files, dirs);
}

static void cmd_sdrd(char *arg)
{
    char *save = NULL;
    char *path = arg != NULL ? strtok_r(arg, " ", &save) : NULL;
    char *s_n = path != NULL ? strtok_r(NULL, " ", &save) : NULL;
    int times = s_n != NULL ? atoi(s_n) : 1;
    if (path == NULL || times < 1 || times > 50) {
        printf("  用法: sdrd <文件路径> [次数 1-50]\n");
        return;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        printf("  sdrd: 打不开 %s(errno %d)\n", path, errno);
        return;
    }
    const size_t CH = 32 * 1024;
    char *buf = heap_caps_malloc(CH, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        fclose(f);
        printf("  sdrd: 内存不足\n");
        return;
    }
    int64_t t0 = esp_timer_get_time();
    uint32_t total = 0;
    int bad = 0;
    for (int t = 0; t < times; t++) {
        rewind(f);
        for (;;) {
            size_t n = fread(buf, 1, CH, f);
            total += (uint32_t)n;
            if (n < CH) {
                if (ferror(f)) bad++;
                break;
            }
        }
    }
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    fclose(f);
    free(buf);
    printf("  sdrd %s: %lu KB ×%d, %lld ms, %lu KB/s%s\n", path, (unsigned long)(total / 1024),
           times, (long long)ms, ms > 0 ? (unsigned long)(total / 1024 * 1000 / ms) : 0,
           bad ? " (读错误!)" : "");
}

/* ==================== 配网 / 页面 / 网络 ==================== */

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
               flow_prov_window() ? "开着" : "关着");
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
    printf("  page %s: %s\n", arg, esp_err_to_name(flow_debug_page(arg)));
}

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

/* 下载一个地址, 分阶段计时(建连 / 响应头 / 响应体)。只丢掉内容, 不存不打。排查下载吞吐:
 * 2026-11-28 板上实测网易云接口的响应体只有几 KB/s, 用它和别的站点对比 */
static void net_get(const char *url)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    int64_t t0 = esp_timer_get_time();
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == NULL) {
        printf("  net get: init 失败\n");
        return;
    }
    esp_err_t err = esp_http_client_open(h, 0);
    int64_t t1 = esp_timer_get_time();
    int status = 0;
    size_t got = 0;
    int64_t t2 = t1, t3 = t1;
    bool complete = false;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(h);
        status = esp_http_client_get_status_code(h);
        t2 = esp_timer_get_time();
        char *buf = malloc(4096);
        if (buf != NULL) {
            for (;;) {
                int n = esp_http_client_read(h, buf, 4096);
                if (n <= 0) break;
                got += (size_t)n;
            }
            free(buf);
        }
        t3 = esp_timer_get_time();
        complete = esp_http_client_is_complete_data_received(h);
    }
    esp_http_client_cleanup(h);
    int body_ms = (int)((t3 - t2) / 1000);
    printf("  net get %s\n", url);
    printf("    %s | http %d | open %d ms | headers %d ms | body %u bytes, %d ms (%d KB/s)%s\n",
           esp_err_to_name(err), status, (int)((t1 - t0) / 1000), (int)((t2 - t1) / 1000), (unsigned)got,
           body_ms, body_ms > 0 ? (int)((uint64_t)got * 1000 / 1024 / (unsigned)body_ms) : 0,
           complete ? "" : " | 没收全");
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
static void cmd_scan(void)
{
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

/* ==================== 歌单 / 取播放地址(M3) ==================== */

static const char *hw_text(unsigned hw, char *buf, size_t cap)
{
    if (hw == 0xFFFFFFFFu) snprintf(buf, cap, "还没动过");
    else snprintf(buf, cap, "%u bytes", hw);
    return buf;
}

static void print_songs(size_t first, size_t n)
{
    size_t count = app_ncm_lib_count();
    if (first >= count) {
        printf("  (没有第 %u 首; 库里 %u 首)\n", (unsigned)first, (unsigned)count);
        return;
    }
    if (n > count - first) n = count - first;
    for (size_t i = 0; i < n; i++) {
        const ncm_song_info_t *s = app_ncm_lib_song(first + i);
        if (s == NULL) break;              /* 载入期间数组被换掉了 */
        printf("  %4u  id %llu  %us  fee %d  %s  \"%s\" - %s\n", (unsigned)(first + i),
               (unsigned long long)s->id, (unsigned)(s->duration_ms / 1000), s->fee,
               s->playable ? "可播" : "不可播", s->name, s->artist);
    }
}

/* 向 ncm 任务要一首歌的地址并等结果(最多 wait 个 tick)。结果按歌的 id 领取: 播放器请求的结果不会被
 * 这里拿走, 反过来也不会(2026-11-29 之前是一条共用的队列)。地址本身不打印 */
static bool ask_song_url(uint64_t song_id, ncm_url_result_t *out, TickType_t wait)
{
    if (app_ncm_request_url(song_id) != ESP_OK) return false;
    TickType_t deadline = xTaskGetTickCount() + wait;
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) return false;
        if (app_ncm_url_take(song_id, out)) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* 播放流走的 CDN 好不好: 取这首歌地址的前 256KB, 最多读 15 秒, 报速度 */
static void song_speed_test(const ncm_url_result_t *r)
{
    enum { WANT = 256 * 1024, LIMIT_MS = 15000 };
    esp_http_client_config_t cfg = {
        .url = r->url.url,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == NULL) {
        printf("  ncm speed: init 失败\n");
        return;
    }
    esp_http_client_set_header(h, "Range", "bytes=0-" "262143");
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_http_client_open(h, 0);
    int status = 0;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(h);
        status = esp_http_client_get_status_code(h);
    }
    int64_t t1 = esp_timer_get_time();
    size_t got = 0;
    char *buf = malloc(8192);
    while (err == ESP_OK && buf != NULL) {
        int left = (int)(LIMIT_MS - (esp_timer_get_time() - t0) / 1000);   /* 15 秒含建连 */
        if (got >= WANT || left <= 0) break;
        int n = esp_http_client_read(h, buf, 8192);
        if (n <= 0) break;
        got += (size_t)n;
    }
    free(buf);
    esp_http_client_cleanup(h);
    int ms = (int)((esp_timer_get_time() - t1) / 1000);
    char host[48];
    const char *hp = strstr(r->url.url, "://");
    hp = (hp != NULL) ? hp + 3 : r->url.url;
    snprintf(host, sizeof(host), "%.40s", hp);
    char *slash = strchr(host, '/');
    if (slash != NULL) *slash = 0;
    printf("  ncm speed %s: %s | http %d | 建连 %d ms | 读 %u 字节用 %d ms",
           host, esp_err_to_name(err), status, (int)((t1 - t0) / 1000), (unsigned)got, ms);
    if (ms > 0) printf(" = %d KB/s", (int)((uint64_t)got * 1000 / 1024 / (unsigned)ms));
    int total_ms = (int)((esp_timer_get_time() - t0) / 1000);
    printf("%s\n", (got >= WANT) ? " (256KB 读满)" : (total_ms >= LIMIT_MS ? " (到时间上限)" : " (提前结束)"));
}

static void cmd_ncm(char *arg)
{
    char hwbuf[24];
    if (arg == NULL) {
        const ncm_playlist_t *pl = app_ncm_lib_playlist();
        printf("  ncm: 歌单 %s | %u / %u 首 | 任务栈高水位 %s\n", cube_lib_state_word(app_ncm_lib_state()),
               (unsigned)app_ncm_lib_count(), pl != NULL ? (unsigned)pl->track_count : 0u,
               hw_text(app_ncm_stack_high_water(), hwbuf, sizeof(hwbuf)));
        if (pl != NULL) {
            printf("  ncm: \"%s\"(id %llu)\n", pl->name, (unsigned long long)pl->id);
        }
        if (app_ncm_lib_count() != 0) print_songs(0, 5);
        printf("  用法: ncm list <起点> | ncm load | ncm unload | ncm probe <0-4> | ncm url <序号> | ncm speed <序号>\n");
    } else if (strncmp(arg, "speed", 5) == 0) {
        size_t idx = (arg[5] == ' ') ? (size_t)atoi(arg + 6) : 0;
        const ncm_song_info_t *s = app_ncm_lib_song(idx);
        if (s == NULL) {
            printf("  ncm speed: 库里没有第 %u 首\n", (unsigned)idx);
            return;
        }
        ncm_url_result_t r;
        if (!ask_song_url(s->id, &r, pdMS_TO_TICKS(60000))) {
            printf("  ncm speed: 60 秒内没有地址\n");
            return;
        }
        if (r.err != ESP_OK || !r.ok) {
            printf("  ncm speed #%u: 取不到地址(%s, code %d)\n", (unsigned)idx, esp_err_to_name(r.err),
                   r.url.code);
            return;
        }
        song_speed_test(&r);
    } else if (strcmp(arg, "load") == 0) {
        printf("  ncm load: %s\n", esp_err_to_name(app_ncm_debug(NCM_DEBUG_LOAD, 0)));
    } else if (strcmp(arg, "unload") == 0) {
        printf("  ncm unload: %s\n", esp_err_to_name(app_ncm_debug(NCM_DEBUG_UNLOAD, 0)));
    } else if (strncmp(arg, "probe", 5) == 0) {
        int step = (arg[5] == ' ') ? atoi(arg + 6) : 0;
        if (step < 0 || step > 6) {
            printf("  ncm probe: 步骤 0-6\n");
            return;
        }
        /* 探测在 ncm 任务里做, 结果看日志(tag ncm) */
        printf("  ncm probe %d: %s\n", step, esp_err_to_name(app_ncm_debug(NCM_DEBUG_PROBE, step)));
    } else if (strncmp(arg, "url", 3) == 0) {
        /* 取一首歌的地址: 结果里只有结论, 地址本身不打印(带签名参数的播放地址不进日志) */
        size_t idx = (arg[3] == ' ') ? (size_t)atoi(arg + 4) : 0;
        const ncm_song_info_t *s = app_ncm_lib_song(idx);
        if (s == NULL) {
            printf("  ncm url: 库里没有第 %u 首\n", (unsigned)idx);
            return;
        }
        ncm_url_result_t r;
        if (!ask_song_url(s->id, &r, pdMS_TO_TICKS(60000))) {
            printf("  ncm url: 60 秒内没有结果\n");
            return;
        }
        char host[48];
        const char *hp = strstr(r.url.url, "://");
        hp = (hp != NULL) ? hp + 3 : r.url.url;
        snprintf(host, sizeof(host), "%.40s", hp);
        char *slash = strchr(host, '/');
        if (slash != NULL) *slash = 0;
        printf("  ncm url #%u (id %llu): 请求 %s | %s | code %d | %s %s br %d | %u 字节 | %s | 主机 %s\n",
               (unsigned)idx, (unsigned long long)r.song_id, esp_err_to_name(r.err),
               r.ok ? "可播" : "播不了", r.url.code, r.url.type, r.url.level, r.url.br,
               (unsigned)r.url.size, r.url.trial ? "只是试听片段" : "完整", r.ok ? host : "-");
    } else if (strncmp(arg, "list", 4) == 0) {
        print_songs((arg[4] == ' ') ? (size_t)atoi(arg + 5) : 0, 20);
    } else if (strncmp(arg, "fake", 4) == 0) {
        int n = (arg[4] == ' ') ? atoi(arg + 5) : 30;
        printf("  ncm fake %d: %s(编造的歌, 调界面用)\n", n, esp_err_to_name(app_ncm_debug(NCM_DEBUG_FAKE, n)));
    } else {
        printf("  ncm: 不认识(%s)\n", arg);
    }
}

/* ==================== 播放器(M3) ==================== */

static void cmd_play(char *arg)
{
    if (arg == NULL) {
        static const char *const st[] = { "停着", "取地址 / 连接中", "播放中", "暂停" };
        cube_player_state_t s = app_player_state();
        unsigned hw = app_player_stack_high_water();
        char hwbuf[24];
        printf("  play: %s | 当前第 %d 首, %lu / %lu 毫秒 | 任务栈高水位 %s\n",
               (unsigned)s < 4 ? st[s] : "?", (int)app_player_index(), (unsigned long)app_player_position_ms(),
               (unsigned long)app_player_duration_ms(), hw_text(hw, hwbuf, sizeof(hwbuf)));
        {
            app_player_diag_t d;
            app_player_diag(&d);
            printf("  play 诊断: 混音器断粮 %lu 次 | 本首认不出的帧 %lu 处", (unsigned long)d.underruns,
                   (unsigned long)d.bad_frames);
            for (int i = 0; i < d.bad_pos_n && i < 8; i++) printf(" @%llu", (unsigned long long)d.bad_pos[i]);
            printf("\n");
            printf("  play 诊断: 码流 %ld Hz%s | 本首已收 %lu 字节, 解到第 %llu 字节 | 混音器里 %lu ms\n",
                   (long)d.rate_hz, d.resampled ? "(线性插值重采样到 48k)" : "", (unsigned long)d.rx_bytes,
                   (unsigned long long)d.dec_bytes,
                   (unsigned long)d.mixer_ms);
            printf("  play 诊断: 网络环里 %lu 字节(当前首 %lu) | 读取 %lu 次(一次 %lu ~ %lu 字节)\n",
                   (unsigned long)d.ring_bytes, (unsigned long)d.ring_cur_bytes, (unsigned long)d.reads,
                   (unsigned long)d.read_min, (unsigned long)d.read_max);
            {
                static const char *const pf[] = { "没有", "取地址", "地址到手", "下载中", "收完" };
                printf("  play 诊断: 这一首 %lu 字节%s, 估计还剩 %ld ms | 淡出增益 %d/32767 | 下一首: %s",
                       (unsigned long)d.file_size, d.file_size != 0 ? "" : "(服务器没给大小)",
                       (long)d.rem_ms, (int)d.fade_q15,
                       d.pf_state < 5 ? pf[d.pf_state] : "?");
                if (d.pf_state != 0 && d.pf_index >= 0) {
                    printf("(第 %ld 首, 已收 %lu 字节)", (long)d.pf_index, (unsigned long)d.pf_rx);
                }
                printf("\n");
            }
            if (d.bad_frames != 0) {
                app_player_bad_evt_t ev[APP_PLAYER_BAD_EVT_MAX];
                int n = app_player_bad_events(ev, APP_PLAYER_BAD_EVT_MAX);
                printf("  play 诊断: 失败现场(共 %d 条):\n", n);
                for (int i = 0; i < n; i++) {
                    printf("    #%d 文件位置 %lu: rc %ld, 消耗 %lu, 帧长 %ld, 比特池 %ld→%ld, 交给解码器 %lu 字节, 环里 %lu, 帧头 %02x%02x%02x%02x 其后 %02x%02x%02x%02x\n",
                           i, (unsigned long)ev[i].file_pos, (long)ev[i].rc, (unsigned long)ev[i].consumed,
                           (long)ev[i].frame_bytes, (long)ev[i].reserv_before, (long)ev[i].reserv_after,
                           (unsigned long)ev[i].pending_len, (unsigned long)ev[i].ring_used,
                           ev[i].hdr[0], ev[i].hdr[1], ev[i].hdr[2], ev[i].hdr[3],
                           ev[i].next[0], ev[i].next[1], ev[i].next[2], ev[i].next[3]);
                }
            }
        }
        printf("  用法: play <序号> 从这一首开始播 | play pause / next / prev / stop | play drop 模拟断线\n");
        printf("        play predict on|off   off = 假装算不出还剩多久(不预取、不做长淡出, 走原来的切歌路)\n");
        printf("        play rec on|off       on = 每次淡出开始时自动录 10 秒混音器的输出(之后用 rec get 取)\n");
    } else if (strcmp(arg, "pause") == 0) {
        app_player_toggle();
        printf("  play pause: 已请求(播放中 → 暂停; 暂停中 → 续播)\n");
    } else if (strcmp(arg, "next") == 0) {
        app_player_next();
        printf("  play next: 已请求\n");
    } else if (strcmp(arg, "prev") == 0) {
        app_player_prev();
        printf("  play prev: 已请求\n");
    } else if (strcmp(arg, "stop") == 0) {
        app_player_stop();
        printf("  play stop: 已请求\n");
    } else if (strcmp(arg, "drop") == 0) {
        app_player_debug(APP_PLAYER_DEBUG_DROP, 0);
        printf("  play drop: 下一圈循环假装断线(验证续播, 看日志)\n");
    } else if (strcmp(arg, "predict on") == 0 || strcmp(arg, "predict off") == 0) {
        int on = (arg[8] == 'o' && arg[9] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_NO_PREDICT, on ? 0 : 1);
        printf("  play predict %s: %s\n", on ? "on" : "off",
               on ? "又按'还剩多久'预取下一首、淡出了" : "假装算不出还剩多久: 不预取、不做长淡出");
    } else if (strcmp(arg, "rec on") == 0 || strcmp(arg, "rec off") == 0) {
        int on = (arg[4] == 'o' && arg[5] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_FADE_REC, on ? 1 : 0);
        printf("  play rec %s: %s\n", on ? "on" : "off",
               on ? "每次淡出开始时自动录 10 秒(录完用 rec get 取回)" : "关了");
    } else if (strcmp(arg, "grab on") == 0 || strcmp(arg, "grab off") == 0) {
        int on = (arg[5] == 'o' && arg[6] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_GRAB, on ? 1 : 0);
        printf("  play grab %s: %s\n", on ? "on" : "off",
               on ? "之后每一首开始下载时留下开头的 96KB(用 pgrab 取回; 不用的时候不占内存)" : "关了");
    } else {
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == NULL || *end != 0 || idx < 0) {
            printf("  play: 不认识(%s)\n", arg);
            return;
        }
        printf("  play %ld: %s\n", idx, esp_err_to_name(app_player_play((int32_t)idx)));
    }
}

/* ==================== 截屏(没有屏幕也能核对排版) ====================
 * 把 LVGL 当前画面截下来(RGB565 原始像素, 每行 w×2 字节), 按 base64 分行从 USB 送出去;
 * 电脑上用 tools/s31pod_console.py shot <文件.bmp> 收(它补上 BMP 文件头), 再用 tools/bmp2png.py
 * 转成 PNG。
 *  - 数据直接走 USB-Serial/JTAG 驱动(usb_serial_jtag_write), 不走 stdout: stdout 还会镜像到
 *    UART0(115200 波特 = 11.5KB/s), 2026-11-28 实测那样传一张要 75 秒;
 *  - 每一行 base64 都是自足的一段(字节数是 3 的倍数), 中途夹进一条日志也只是丢那一小段;
 *  - 传的期间把日志关掉; 结尾带全部字节的校验和。 */
static const char SHOT_B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
#define SHOT_MAX_W   460
#define SHOT_BUF     4096
static uint8_t *s_shot_buf;                   /* CLI 任务独占; 懒分配落 PSRAM(不占内部 RAM, 也不占 8KB 的栈) */
static size_t   s_shot_used;
static uint32_t *s_shot_sum;

/* 驱动的发送环形缓冲不大(默认配置只有几百字节), 一次写不进去这么多: 小块地写, 写不进就等 */
#define SHOT_CHUNK   128
static uint32_t s_shot_lost;                  /* 没发出去的字节数 */

static void shot_flush(void)
{
    size_t sent = 0;
    while (sent < s_shot_used) {
        size_t n = s_shot_used - sent;
        if (n > SHOT_CHUNK) n = SHOT_CHUNK;
        int w = usb_serial_jtag_write_bytes(s_shot_buf + sent, n, pdMS_TO_TICKS(2000));
        if (w <= 0) {
            s_shot_lost += (uint32_t)(s_shot_used - sent);
            break;
        }
        sent += (size_t)w;
    }
    s_shot_used = 0;
}

/* 一段字节 → base64, 攒进缓冲(缓冲快满就先发出去)。take 每次取 3 的倍数个字节, 行内自足 */
/* 发送缓冲懒分配(PSRAM)。shot 和 rec 共用: 2026-11-28 rec 第一次用时漏了这一步, 往空地址写
 * 数据把固件弄崩过(Store access fault) */
static bool shot_buf_ready(void)
{
    return s_shot_buf != NULL || cube_psram_static((void **)&s_shot_buf, SHOT_BUF) != NULL;
}

static void shot_b64_print(const uint8_t *p, size_t n)
{
    char line[81];
    if (!shot_buf_ready()) {
        *s_shot_sum += 0xFF;                  /* 发不出去: 校验和对不上, 电脑端会报错 */
        return;
    }
    for (size_t i = 0; i < n; i++) *s_shot_sum += p[i];
    while (n > 0) {
        size_t take = (n < 57) ? n : 57;          /* 57 字节 → 76 个字符 */
        size_t o = 0;
        for (size_t i = 0; i < take; i += 3) {
            uint32_t v = (uint32_t)p[i] << 16;
            if (i + 1 < take) v |= (uint32_t)p[i + 1] << 8;
            if (i + 2 < take) v |= p[i + 2];
            line[o++] = SHOT_B64[(v >> 18) & 63];
            line[o++] = SHOT_B64[(v >> 12) & 63];
            line[o++] = (i + 1 < take) ? SHOT_B64[(v >> 6) & 63] : '=';
            line[o++] = (i + 2 < take) ? SHOT_B64[v & 63] : '=';
        }
        line[o++] = '\n';
        if (s_shot_used + o > SHOT_BUF) shot_flush();
        memcpy(s_shot_buf + s_shot_used, line, o);
        s_shot_used += o;
        p += take;
        n -= take;
    }
}

static void cmd_shot(void)
{
    lv_draw_buf_t *buf = NULL;
    if (lvgl_port_lock(pdMS_TO_TICKS(3000))) {
        buf = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
        lvgl_port_unlock();
    }
    if (buf == NULL) {
        printf("  shot: 截屏失败(拿不到 LVGL 锁, 或内存不够)\n");
        return;
    }
    int32_t w = buf->header.w, h = buf->header.h, stride = buf->header.stride;
    if (cube_psram_static((void **)&s_shot_buf, SHOT_BUF) == NULL) {
        printf("  shot: 内存不够\n");
        lv_draw_buf_destroy(buf);
        return;
    }
    if (w <= 0 || h <= 0 || w > SHOT_MAX_W) {
        printf("  shot: 画面尺寸不对(%ld x %ld)\n", (long)w, (long)h);
        lv_draw_buf_destroy(buf);
        return;
    }
    uint32_t sum = 0;
    s_shot_sum = &sum;
    s_shot_used = 0;
    s_shot_lost = 0;
    esp_log_level_t old_level = esp_log_level_get("*");
    esp_log_level_set("*", ESP_LOG_NONE);
    fflush(stdout);
    int64_t t0 = esp_timer_get_time();
    printf("SHOT-BEGIN %ld %ld\n", (long)w, (long)h);
    fflush(stdout);
    for (int32_t y = 0; y < h; y++) {
        shot_b64_print(buf->data + (size_t)y * (size_t)stride, (size_t)w * 2);
    }
    shot_flush();
    esp_log_level_set("*", old_level);
    lv_draw_buf_destroy(buf);
    printf("SHOT-END %u\n", (unsigned)(sum & 0xFFFF));
    printf("  shot: %ld x %ld, %u 字节, %d 毫秒%s\n", (long)w, (long)h, (unsigned)((uint32_t)w * (uint32_t)h * 2),
           (int)((esp_timer_get_time() - t0) / 1000),
           s_shot_lost != 0 ? "(有字节没发出去!)" : "");
}

/* ==================== 注入触摸(调界面) ==================== */

static void cmd_tap(char *arg)
{
    int x = -1, y = -1;
    if (arg == NULL || sscanf(arg, "%d %d", &x, &y) != 2 || x < 0 || x >= 460 || y < 0 || y >= 460) {
        printf("  用法: tap <x> <y>   在这个点按一下(屏幕坐标 0..459)\n");
        return;
    }
    printf("  tap (%d, %d): %s\n", x, y, esp_err_to_name(ui_port_touch_inject(x, y, x, y, 120)));
}

static void cmd_drag(char *arg)
{
    int x0 = -1, y0 = -1, x1 = -1, y1 = -1;
    int ms = 300;
    int n = (arg != NULL) ? sscanf(arg, "%d %d %d %d %d", &x0, &y0, &x1, &y1, &ms) : 0;
    bool ok = n >= 4 && x0 >= 0 && x0 < 460 && y0 >= 0 && y0 < 460 && x1 >= 0 && x1 < 460 && y1 >= 0 && y1 < 460;
    if (!ok) {
        printf("  用法: drag <x0> <y0> <x1> <y1> [毫秒=300]   从一点拖到另一点再松开\n");
        return;
    }
    printf("  drag (%d, %d) → (%d, %d) %d ms: %s\n", x0, y0, x1, y1, ms,
           esp_err_to_name(ui_port_touch_inject(x0, y0, x1, y1, ms)));
}

/* ==================== 录混音器的输出(排障: "杂音"在哪一段) ====================
 * 把混音器送进 I2S 之前的数字样本录 N 秒(1 ~ 10), 存成 WAV(48k 立体声 16 位), 按 base64 分行送出
 * (传输方式同 shot)。电脑上: tools/s31pod_console.py rec <文件.wav>。数字流干净而耳机里仍有杂音,
 * 毛病就在 I2S / DAC / 供电这一段。 */
static void put_le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* 把录好的送出去(WAV 头 + 样本), 然后释放 */
static void rec_send(void)
{
    const int16_t *pcm = audio_mixer_debug_data();
    size_t frames = audio_mixer_debug_recorded();
    if (pcm == NULL || frames == 0) {
        printf("  rec: 没录到\n");
        audio_mixer_debug_free();
        return;
    }
    uint8_t hdr[44] = { 0 };
    uint32_t data = (uint32_t)(frames * 4);
    uint32_t rate = (uint32_t)CONFIG_ESP_POD_MIXER_RATE;
    memcpy(hdr + 0, "RIFF", 4);
    put_le32(hdr + 4, 36 + data);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    put_le32(hdr + 16, 16);
    hdr[20] = 1;                                  /* PCM */
    hdr[22] = 2;                                  /* 声道数 */
    put_le32(hdr + 24, rate);
    put_le32(hdr + 28, rate * 4);
    hdr[32] = 4;                                  /* 块对齐 */
    hdr[34] = 16;                                 /* 位深 */
    memcpy(hdr + 36, "data", 4);
    put_le32(hdr + 40, data);

    esp_log_level_t old_level = esp_log_level_get("*");
    esp_log_level_set("*", ESP_LOG_NONE);
    fflush(stdout);
    uint32_t sum = 0;
    s_shot_sum = &sum;
    s_shot_used = 0;
    int64_t t0 = esp_timer_get_time();
    printf("REC-BEGIN %u\n", (unsigned)(44 + data));
    fflush(stdout);
    shot_b64_print(hdr, sizeof(hdr));
    shot_b64_print((const uint8_t *)pcm, data);
    shot_flush();
    esp_log_level_set("*", old_level);
    printf("REC-END %u\n", (unsigned)(sum & 0xFFFF));
    printf("  rec: %u 帧 = %u 毫秒, 传送 %d 毫秒\n", (unsigned)frames,
           (unsigned)(frames * 1000u / rate), (int)((esp_timer_get_time() - t0) / 1000));
    audio_mixer_debug_free();
}

/* rec [秒]: 开始录 N 秒, 立刻返回(录音期间还能发别的命令)。rec get: 把已经录好的送出
 * (`play rec on` 之后淡出时自动录的那一段也是这么取); 还在录就等它录完 */
static void cmd_rec(char *arg)
{
    if (arg != NULL && strcmp(arg, "get") == 0) {
        if (!audio_mixer_debug_recording() && audio_mixer_debug_data() == NULL) {
            printf("  rec get: 没有录好的(先 play rec on, 等一次淡出)\n");
            return;
        }
        int64_t t0 = esp_timer_get_time();
        while (audio_mixer_debug_recording() && esp_timer_get_time() - t0 < 12000000) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (audio_mixer_debug_recording()) {
            printf("  rec get: 还在录, 稍后再取\n");
            return;
        }
        rec_send();
        return;
    }
    int secs = (arg != NULL) ? atoi(arg) : 5;
    if (secs < 1 || secs > 10) {
        printf("  用法: rec [秒=5]   录混音器的输出(1 ~ 10 秒), 存成 WAV 送出 | rec get 取回自动录的那一段\n");
        return;
    }
    esp_err_t err = audio_mixer_debug_record(secs);
    if (err != ESP_OK) {
        printf("  rec: %s\n", esp_err_to_name(err));
        return;
    }
    printf("  rec: 录 %d 秒…(控制台不等着; 录完用 rec get 取回)\n", secs);
}

/* ==================== 抓压缩数据(排障: 在电脑上复现解码问题) ==================== */
static void cmd_pgrab(void)
{
    const uint8_t *data = app_player_grab_data();
    size_t len = app_player_grab_len();
    if (data == NULL || len == 0) {
        printf("  pgrab: 还没有数据(先 `play grab on`, 再播一首)\n");
        return;
    }
    esp_log_level_t old_level = esp_log_level_get("*");
    esp_log_level_set("*", ESP_LOG_NONE);
    fflush(stdout);
    uint32_t sum = 0;
    s_shot_sum = &sum;
    s_shot_used = 0;
    printf("GRAB-BEGIN %u\n", (unsigned)len);
    fflush(stdout);
    shot_b64_print(data, len);
    shot_flush();
    esp_log_level_set("*", old_level);
    printf("GRAB-END %u\n", (unsigned)(sum & 0xFFFF));
    printf("  pgrab: %u 字节\n", (unsigned)len);
}

/* ==================== 控件树(排障) ====================
 * 当前屏幕上每个控件的类名、绝对坐标、大小、是否隐藏; 标签带前 24 个字节。配合 shot 用:
 * 画面上少了个东西时, 先看它是在、是被藏了、还是被挪到别处 */
static const char *obj_kind(lv_obj_t *o)
{
    if (lv_obj_check_type(o, &lv_label_class)) return "label";
    if (lv_obj_check_type(o, &lv_button_class)) return "button";
    if (lv_obj_check_type(o, &lv_canvas_class)) return "canvas";
    if (lv_obj_check_type(o, &lv_slider_class)) return "slider";
    return "obj";
}

static void utree_dump(lv_obj_t *o, int depth)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    printf("  %*s%s%-8s x=%d y=%d w=%d h=%d", depth * 2, "",
           lv_obj_is_hidden(o) ? "[隐] " : "      ", obj_kind(o), (int)a.x1, (int)a.y1,
           (int)(a.x2 - a.x1 + 1), (int)(a.y2 - a.y1 + 1));
    if (lv_obj_check_type(o, &lv_label_class)) {
        char t[25];
        cube_utf8_copy(t, sizeof(t), lv_label_get_text(o));   /* 24 字节以内, 不把汉字切成两半 */
        printf("  \"%s\"", t);
    }
    printf("\n");
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n && depth < 5; i++) utree_dump(lv_obj_get_child(o, (int32_t)i), depth + 1);
}

static void cmd_utree(void)
{
    if (!lvgl_port_lock(pdMS_TO_TICKS(2000))) {
        printf("  utree: 拿不到 LVGL 锁\n");
        return;
    }
    lv_obj_t *scr = lv_screen_active();
    lv_obj_update_layout(scr);
    utree_dump(scr, 0);
    lvgl_port_unlock();
}

/* 诊断(2026-11-29 从 app_storage 挪到这里: 它只是打印, 不属于存储服务): 已挂载 → 文件写读自检(用
 * logs/probe.txt); 未挂载 → 把 TF 卡引脚配成上拉输入读电平 */
static void cmd_sdprobe(void)
{
    if (app_storage_ok()) {
        /* 已挂载: 文件系统级写读自检(不动缓存, 用 logs/probe.txt) */
        const char *msg = "sd rw probe";
        esp_err_t e = app_storage_write("logs/probe.txt", msg, strlen(msg));
        size_t n = 0;
        char *back = app_storage_read("logs/probe.txt", &n);
        printf("  probe: 已挂载, 文件写读: %s/%s '%s'\n", esp_err_to_name(e),
               back ? "read-ok" : "READ-FAIL", back ? back : "");
        free(back);
        return;
    }
    /* 未挂载: 全脚输入上拉读基准(卡在位时 D0..D3 被卡内上拉稳定拉高; 无卡悬空读上拉) */
    const int pins[] = { BOARD_PIN_TF_CLK, BOARD_PIN_TF_CMD,
                         BOARD_PIN_TF_D0, BOARD_PIN_TF_D1,
                         BOARD_PIN_TF_D2, BOARD_PIN_TF_D3 };
    gpio_config_t in = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        in.pin_bit_mask |= 1ULL << pins[i];
    }
    gpio_config(&in);
    vTaskDelay(pdMS_TO_TICKS(2));
    printf("  probe(未挂载): clk=%d cmd=%d d0=%d d1=%d d2=%d d3=%d\n",
           gpio_get_level(BOARD_PIN_TF_CLK),
           gpio_get_level(BOARD_PIN_TF_CMD),
           gpio_get_level(BOARD_PIN_TF_D0),
           gpio_get_level(BOARD_PIN_TF_D1),
           gpio_get_level(BOARD_PIN_TF_D2),
           gpio_get_level(BOARD_PIN_TF_D3));
}

/* ==================== 命令分发 ==================== */

static void handle_line(char *line)
{
    char *sp = strchr(line, ' ');
    char *arg = NULL;
    if (sp != NULL) {
        *sp = 0;
        arg = sp + 1;
        while (*arg == ' ') arg++;
    }
    if (strcmp(line, "help") == 0) {
        printf("  mem            内存预算审计+分域水位 | memcheck 堆完整性 | tasks 各任务栈高水位与栈位置(内部/PSRAM)\n"
               "  batt           电池/充电读数(VBUS 电压可当屏幕电流表: 全白比全黑低 50~60mV)\n"
               "  rtc            RTC/系统时间 | rtcset <unix秒> 断网校时\n"
               "  key [sim <power|bottom> <click|long>]   底部按键与熄屏状态 | 模拟一次按键(与真按键同一个事件)\n"
               "  tp             读一拍触摸(原始坐标+屏幕坐标) | tplog <0|1> 触摸边沿日志开关\n"
               "  tone [Hz] [ms] [音量%%]   耳机测试音(默认 440 2000 30; 第一次用小音量)\n"
               "                             末尾加 fade <第几ms> <淡出ms>: 放到那儿时由混音器淡出后停(不联网, 核对停声淡出)\n"
               "  audio          音频链路状态 | dac 读 DAC 寄存器 | vol <0-100> 音量\n"
               "  bl <0-100>     亮度 | disp ... 显示直写排查(bars/solid/bl/off/on/cmd/ui)\n"
               "  ls [目录]      SD 卡目录 | sdretry 重挂载 | sdprobe 自检 | sdrd <文件> [次数] 测速\n"
               "  sdtest [MB]    SD 读写自检\n"
               "  prov | prov start | prov stop   配网窗口(状态 / 开 / 关)\n"
               "  page <touch|prov|net|login|home|auto>  调试: 强制显示某一页(auto = 交还自动流程)\n"
               "  net [forget|dummy|diag [主机]]  WiFi 链路与凭据有无 | forget 忘掉已存的 WiFi | dummy 存假凭据(自检用)\n"
               "                                     | diag 网络分段计时(DNS / TCP 连接, 各 3 次; 默认测网易云接口的域名)\n"
               "                                     | get <http地址> 下载测速(分阶段计时, 只丢不存; 12 秒超时)\n"
               "  scan           扫描周边 WiFi(不打热点名)\n"
               "  login | login refresh | login logout   网易云登录态(状态 / 刷新二维码 / 退出登录)\n"
               "  ncm            喜欢的音乐: 状态与前 5 首 | ncm list <起点> 再列 20 首 | ncm load / unload 重载 / 丢掉\n"
               "  ncm probe <0-6>  探测接口形态(0 全部 / 1 歌单列表 / 2 歌单详情 / 3 歌曲详情 / 4 取址 / 5 喜欢列表), 看日志\n"
               "                                     | probe 6 喜欢列表与歌单详情两种拿法的顺序对比\n"
               "  ncm url <序号>  取这一首的播放地址(只打印结论, 不打印地址) | ncm speed <序号>  读前 256KB 测播放流速度\n"
               "  play            播放器状态 | play <序号> 从这一首开始播 | play pause(暂停 / 续播) / next / prev / stop | drop 模拟断线\n"
               "                  | play predict on|off(off = 不预取、不做长淡出) | play rec on|off(淡出时自动录 10 秒)\n"
               "                  | play grab on|off(打开排障抓取: 每首开头留 96KB, 用 pgrab 取)\n"
               "  shot           截屏: 当前画面按 base64 送出(电脑上 tools/s31pod_console.py shot <文件.bmp>)\n"
"  utree          当前页面的控件树(类名 / 坐标 / 大小 / 是否隐藏): 画面上少了东西时先看它\n"
               "  rec [秒]       开始录混音器的输出(1~10 秒, 立刻返回) | rec get 录好后取回 WAV(电脑上 tools/s31pod_console.py rec <文件.wav>)\n"
               "  pgrab          把一首歌开头收到的 96KB 压缩数据送出(电脑上复现解码问题用: 先 play grab on 再播: grab 子命令)\n"
               "  tap <x> <y>    注入一次点按 | drag <x0> <y0> <x1> <y1> [毫秒] 注入一次拖动(没有手指也能调界面)\n"
               "  reboot         软复位\n");
    } else if (strcmp(line, "mem") == 0) {
        mem_budget_dump();
    } else if (strcmp(line, "memcheck") == 0) {
        /* TLSF 全域完整性校验(只读诊断: 逐块走查空闲链/魔数) */
        bool ok = heap_caps_check_integrity(MALLOC_CAP_INVALID, true);
        printf("  heap integrity: %s\n", ok ? "PASS" : "CORRUPT");
    } else if (strcmp(line, "tasks") == 0) {
        cmd_tasks();
    } else if (strcmp(line, "batt") == 0) {
        cmd_batt();
    } else if (strcmp(line, "rtc") == 0) {
        cmd_rtc();
    } else if (strcmp(line, "rtcset") == 0) {
        cmd_rtcset(arg);
    } else if (strcmp(line, "key") == 0) {
        cmd_key(arg);
    } else if (strcmp(line, "tp") == 0) {
        cmd_tp();
    } else if (strcmp(line, "tplog") == 0) {
        cmd_tplog(arg);
    } else if (strcmp(line, "tone") == 0) {
        cmd_tone(arg);
    } else if (strcmp(line, "audio") == 0) {
        cmd_audio();
    } else if (strcmp(line, "dac") == 0) {
        drv_audio_dump_dac();
    } else if (strcmp(line, "vol") == 0) {
        cmd_vol(arg);
    } else if (strcmp(line, "bl") == 0) {
        cmd_bl(arg);
    } else if (strcmp(line, "disp") == 0) {
        /* 显示链路人工排查(main/display_debug.c): 绕开 LVGL 直写面板, 分段验证 */
        (void)display_debug_cmd(arg);
    } else if (strcmp(line, "ls") == 0) {
        cmd_ls(arg);
    } else if (strcmp(line, "sdrd") == 0) {
        cmd_sdrd(arg);
    } else if (strcmp(line, "sdretry") == 0) {
        printf("  sd retry: %s\n", esp_err_to_name(app_storage_mount()));
    } else if (strcmp(line, "sdprobe") == 0) {
        cmd_sdprobe();
    } else if (strcmp(line, "sdtest") == 0) {
        sd_bench_run(arg != NULL ? atoi(arg) : 8);
    } else if (strcmp(line, "prov") == 0) {
        cmd_prov(arg);
    } else if (strcmp(line, "page") == 0) {
        cmd_page(arg);
    } else if (strcmp(line, "net") == 0) {
        cmd_net(arg);
    } else if (strcmp(line, "scan") == 0) {
        cmd_scan();
    } else if (strcmp(line, "login") == 0) {
        cmd_login(arg);
    } else if (strcmp(line, "ncm") == 0) {
        cmd_ncm(arg);
    } else if (strcmp(line, "play") == 0) {
        cmd_play(arg);
    } else if (strcmp(line, "shot") == 0) {
        cmd_shot();
    } else if (strcmp(line, "utree") == 0) {
        cmd_utree();
    } else if (strcmp(line, "rec") == 0) {
        cmd_rec(arg);
    } else if (strcmp(line, "pgrab") == 0) {
        cmd_pgrab();
    } else if (strcmp(line, "tap") == 0) {
        cmd_tap(arg);
    } else if (strcmp(line, "drag") == 0) {
        cmd_drag(arg);
    } else if (strcmp(line, "reboot") == 0) {
        printf("  rebooting...\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else {
        printf("  未知命令(%s), help 查看\n", line);
    }
    fflush(stdout);
}

/* 行装配状态机 */
static char s_line[CLI_LINE_MAX];
static int s_len;

static void cli_char(uint8_t ch)
{
    if (ch == '\r' || ch == '\n') {
        printf("\r\n");
        if (s_len > 0) {
            s_line[s_len] = 0;
            s_len = 0;
            handle_line(s_line);
        }
    } else if (ch == 0x08 || ch == 0x7f) {      /* 退格 */
        if (s_len > 0) {
            s_len--;
            printf("\b \b");
        }
    } else if (s_len == 0 && (ch & 0x80)) {
        /* 行首噪声字节(esp-cube 实测 0xFF: 主机打开串口的 DTR 切换毛刺)—— 命令恒以
         * ASCII 开头, 直接丢弃; 行中 UTF-8 不受影响 */
    } else if (s_len < CLI_LINE_MAX - 1 && ch >= 0x20 && ch != 0x7f) {
        s_line[s_len++] = (char)ch;
        putchar(ch);                        /* 本地回显 */
        fflush(stdout);
    }
}

static void cli_task(void *arg)
{
    (void)arg;
    const usb_serial_jtag_driver_config_t usj_cfg =
        USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install((usb_serial_jtag_driver_config_t *)&usj_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "usb-serial/jtag driver install failed: no console input");
        vTaskDelete(NULL);
        return;
    }

    printf("\r\n=== esp-pod CLI(help 查看命令) ===\r\n");
    for (;;) {
        uint8_t ub[32];
        int m = usb_serial_jtag_read_bytes(ub, sizeof(ub), pdMS_TO_TICKS(100));
        for (int i = 0; i < m; i++) {
            cli_char(ub[i]);
        }
    }
}

esp_err_t cli_start(void)
{
    /* 栈预分配: 控制台是排障通道, 链接期占位(运行期分配失败曾致 esp-cube 无控制台)。
     * RTCRAM 定置(非 DMA/非实时栈入 LP SRAM, 释放 HP DRAM): esp-cube v6.1 板上实证。 */
    static StaticTask_t s_cli_tcb;
    static StackType_t s_cli_stack[CUBE_TASK_CLI_STACK / sizeof(StackType_t)]
        __attribute__((section(".rtc.bss")));
    TaskHandle_t h = xTaskCreateStatic(cli_task, CUBE_TASK_CLI_NAME,
                                       CUBE_TASK_CLI_STACK, NULL,
                                       CUBE_TASK_CLI_PRIO,
                                       s_cli_stack, &s_cli_tcb);
    return h != NULL ? ESP_OK : ESP_FAIL;
}
