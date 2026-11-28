/*
 * cli.c —— USB 控制台命令行(L5 排障入口)
 *
 * 搬自 esp-cube main/cli.c(2026-11-28), 大幅裁剪: 只留 M0 骨架的排障命令。输入通道只保留
 * USB-Serial/JTAG —— Pod 只引出 USB, 没有 UART 排针, 这是唯一的命令输入口(控制台 TX
 * 保持 esp_stdio 默认直写路径, 不装 UART 驱动: esp-cube 实测 uart_vfs_dev_use_driver
 * 在 IDF6 控制台上会 vfprintf 递归爆栈)。
 *
 * 命令一览(help):
 *   mem / memcheck / tasks          内存: 预算审计+分域水位 / 堆完整性 / 各任务栈高水位与栈位置
 *   batt                            电池/充电读数(直读 PMIC; VBUS 电压可当"屏幕电流表")
 *   rtc | rtcset <unix秒>           RTC/系统时间 | 断网校时
 *   key                             底部按键状态
 *   tp | tplog <0|1>                读一拍触摸(原始坐标+屏幕坐标) | 触摸边沿日志开关
 *   tone [Hz] [ms] [音量%]          耳机测试音(走完整播放链路; 默认 440 2000 30)
 *   audio | dac                     音频链路状态 | 读 DAC 寄存器
 *   vol <0-100> | bl <0-100>        音量 | 亮度(持 LVGL 锁)
 *   disp ...                        显示直写排查(main/display_debug.c)
 *   ls | sdretry | sdprobe | sdrd | sdtest   SD 卡
 *   prov | prov start | prov stop   配网窗口(状态 / 开窗 / 关窗)
 *   page <touch|prov|net|auto>      调试: 强制显示某一页(auto = 交还给自动流程)
 *   net [forget|dummy]             WiFi 链路(热点名/信号/IP)与凭据有无 | 忘掉已存的 WiFi | 存假凭据(自检)
 *   scan                            扫描周边 WiFi(验证配网窗口期的扫描; 不打热点名)
 *   login | login refresh | login logout   网易云登录态(状态 / 刷新二维码 / 退出登录)
 *   reboot                          软复位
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
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_system.h"

#include "cube_tasks.h"
#include "cubecore.h"            /* CUBE_KEY_BOTTOM */
#include "board_pins.h"          /* BOARD_DAC_IDLE_PD_MS */
#include "sdkconfig.h"
#include "drv_touch.h"           /* drv_touch_sample_t */
#include "drv_board.h"
#include "drv_audio.h"
#include "audio_mixer.h"
#include "app_board.h"
#include "app_storage.h"
#include "ui_model.h"
#include "mem_budget.h"
#include "display_debug.h"
#include "audio_test.h"
#include "app_net.h"
#include "app_prov_web.h"
#include "app_ncm.h"
#include "app_session.h"
#include "flow.h"

/* main/ui_port_esp.c */
extern esp_err_t ui_port_touch_sample(drv_touch_sample_t *out);
extern void ui_port_touch_log(bool on);
extern bool ui_port_touch_log_enabled(void);
extern uint32_t ui_port_touch_fail_count(void);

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

static void cmd_key(void)
{
    printf("  key: bottom raw=%d stable_down=%d(电源键只有短/长按事件, 无按住态; 按键时看 KEY 日志行)\n",
           drv_board_btn_pressed(), app_board_key_down(CUBE_KEY_BOTTOM));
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
    int hz = 440, ms = 2000, vol = 30;
    char a[16] = "", b[16] = "", c[16] = "";
    int n = arg != NULL ? sscanf(arg, "%15s %15s %15s", a, b, c) : 0;
    if (n >= 1) hz = atoi(a);
    if (n >= 2) ms = atoi(b);
    if (n >= 3) vol = atoi(c);
    if (hz <= 0 || ms <= 0 || vol < 0) {
        printf("  用法: tone [Hz 20-8000] [ms 50-10000] [音量%% 0-100](默认 440 2000 30)\n");
        return;
    }
    printf("  tone: %dHz %dms vol=%d%% —— 请戴耳机听\n", hz, ms, vol);
    fflush(stdout);
    esp_err_t err = audio_test_tone(hz, ms, vol);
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
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    audio_mixer_set_master_volume(pct);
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

/* ==================== 命令分发 ==================== */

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
        printf("  用法: page <touch|prov|net|login|auto>\n");
        return;
    }
    printf("  page %s: %s\n", arg, esp_err_to_name(flow_debug_page(arg)));
}

static void cmd_net(char *arg)
{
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
               "  key            底部按键状态\n"
               "  tp             读一拍触摸(原始坐标+屏幕坐标) | tplog <0|1> 触摸边沿日志开关\n"
               "  tone [Hz] [ms] [音量%%]   耳机测试音(默认 440 2000 30; 第一次用小音量)\n"
               "  audio          音频链路状态 | dac 读 DAC 寄存器 | vol <0-100> 音量\n"
               "  bl <0-100>     亮度 | disp ... 显示直写排查(bars/solid/bl/off/on/cmd/ui)\n"
               "  ls [目录]      SD 卡目录 | sdretry 重挂载 | sdprobe 自检 | sdrd <文件> [次数] 测速\n"
               "  sdtest [MB]    SD 读写自检\n"
               "  prov | prov start | prov stop   配网窗口(状态 / 开 / 关)\n"
               "  page <touch|prov|net|login|auto>  调试: 强制显示某一页(auto = 交还自动流程)\n"
               "  net [forget|dummy]  WiFi 链路与凭据有无 | forget 忘掉已存的 WiFi | dummy 存假凭据(自检用)\n"
               "  scan           扫描周边 WiFi(不打热点名)\n"
               "  login | login refresh | login logout   网易云登录态(状态 / 刷新二维码 / 退出登录)\n"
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
        cmd_key();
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
        app_storage_probe();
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
