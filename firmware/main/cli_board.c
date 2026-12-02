/*
 * cli_board.c —— 控制台命令: 板级(约定见 cli_internal.h)
 *
 * 内存与任务、电池、RTC、按键、触摸、音频、亮度、显示直写、SD 卡。函数体 2026-11-29 从 cli.c 原样搬来
 * (架构重构批次 F); 处理函数的签名统一成 void f(char *arg), 不带参数的在开头 (void)arg。
 */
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
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"

#include "cubecore.h"            /* CUBE_KEY_BOTTOM、夹取 */
#include "pod_events.h"
#include "board_pins.h"          /* BOARD_DAC_IDLE_PD_MS */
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

#include "cli_internal.h"

/* ==================== 内存 ==================== */

static void cmd_tasks(char *arg)
{
    (void)arg;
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

static void cmd_mem(char *arg)
{
    (void)arg;
    mem_budget_dump();
}

static void cmd_memcheck(char *arg)
{
    (void)arg;
    /* TLSF 全域完整性校验(只读诊断: 逐块走查空闲链/魔数) */
    bool ok = heap_caps_check_integrity(MALLOC_CAP_INVALID, true);
    printf("  heap integrity: %s\n", ok ? "PASS" : "CORRUPT");
}

/* 任务栈高水位 → 文字(控制台的几处状态输出共用) */
const char *cli_hw_text(unsigned hw, char *buf, size_t cap)
{
    if (hw == 0xFFFFFFFFu) snprintf(buf, cap, "还没动过");
    else snprintf(buf, cap, "%u bytes", hw);
    return buf;
}

/* ==================== 板级外设 ==================== */

static void cmd_batt(char *arg)
{
    (void)arg;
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

static void cmd_rtc(char *arg)
{
    (void)arg;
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
    if (err == ESP_OK) cmd_rtc(NULL);
}

static void cmd_key(char *arg)
{
    if (arg == NULL) {
        printf("  key: bottom raw=%d stable_down=%d screen=%s(电源键只有短/长按事件, 无按住态; 按键时看 KEY 日志行)\n",
               drv_board_btn_pressed(), app_board_key_down(CUBE_KEY_BOTTOM),
               ui_port_screen_off() ? "off" : "on");
        return;
    }
    /* 模拟: 发与板级监测同一个 CUBE_EVT_KEY, 之后走的是与真按键完全相同的语义(main/shell.c)。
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

static void cmd_tp(char *arg)
{
    (void)arg;
    char diag[160];
    ui_port_touch_diag(diag, sizeof(diag));
    drv_touch_sample_t s;
    esp_err_t err = ui_port_touch_sample(&s);
    if (err != ESP_OK) {
        printf("  tp: %s(触摸芯片没起来? 看开机日志 cst820 up / touch degraded)\n", esp_err_to_name(err));
        printf("  %s\n", diag);
        return;
    }
    printf("  tp: %s raw=(%u,%u) screen=(%u,%u) points=%u | 累计读失败 %u\n",
           s.pressed ? "按下" : "松开", (unsigned)s.raw_x, (unsigned)s.raw_y,
           (unsigned)s.x, (unsigned)s.y, (unsigned)s.points,
           (unsigned)ui_port_touch_fail_count());
    /* 触摸芯片好、屏幕也刷, 手指却没反应: 多半是输入设备没建起来 —— 看这一行 */
    printf("  %s\n", diag);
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

static void cmd_audio(char *arg)
{
    (void)arg;
    drv_audio_state_t st;
    drv_audio_get_state(&st);
    printf("  audio: driver ready=%d hp_on=%d dac_sleeping=%d state=%s | mixer vol=%d%%\n",
           st.ready, st.hp_on, st.dac_sleeping, st.dac_state,
           audio_mixer_get_master_volume());
    printf("  (dac_idle_power_down=%dms; 排查不出声: 先看 `dac`, 再看日志有无 \"DAC wake\"; "
           "仍不行把 Kconfig ESP_POD_DAC_IDLE_PD_MS 设 0 重编)\n",
           (int)BOARD_DAC_IDLE_PD_MS);
}

static void cmd_dac(char *arg)
{
    (void)arg;
    drv_audio_dump_dac();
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
        printf("  用法: bl <0-100>(当前 %d)\n", ui_model()->sys.brightness);
        return;
    }
    ui_ctl_set_brightness((int)pct);
    printf("  bl %ld: %s\n", pct, ui_model()->sys.brightness == (int)pct ? "ok" : "failed");
}

/* ==================== 显示直写 ==================== */

static void cmd_disp(char *arg)
{
    /* 显示链路人工排查(main/display_debug.c): 绕开 LVGL 直写面板, 分段验证 */
    (void)display_debug_cmd(arg);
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

static void cmd_sdretry(char *arg)
{
    (void)arg;
    printf("  sd retry: %s\n", esp_err_to_name(app_storage_mount()));
}

static void cmd_sdtest(char *arg)
{
    sd_bench_run(arg != NULL ? atoi(arg) : 8);
}

/* 诊断(2026-11-29 从 app_storage 挪到控制台: 它只是打印, 不属于存储服务): 已挂载 → 文件写读自检(用
 * logs/probe.txt); 未挂载 → 把 TF 卡引脚配成上拉输入读电平 */
static void cmd_sdprobe(char *arg)
{
    (void)arg;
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

/* ==================== 命令表 ==================== */

const cli_cmd_t cli_board_cmds[] = {
    CLI_CMD("mem", NULL, "内存预算审计 + 分域水位", cmd_mem),
    CLI_CMD("memcheck", NULL, "堆完整性", cmd_memcheck),
    CLI_CMD("tasks", NULL, "各任务栈高水位与栈位置(内部 / PSRAM)", cmd_tasks),
    CLI_CMD("batt", NULL, "电池 / 充电读数(VBUS 电压可当屏幕电流表: 全白比全黑低 50~60mV)", cmd_batt),
    CLI_CMD("rtc", NULL, "RTC / 系统时间", cmd_rtc),
    CLI_CMD("rtcset", "<unix秒>", "断网校时", cmd_rtcset),
    CLI_CMD("key", "[sim <power|bottom> <click|long>]",
            "底部按键与熄屏状态 | 模拟一次按键(与真按键同一个事件)", cmd_key),
    CLI_CMD("tp", NULL, "读一拍触摸(原始坐标 + 屏幕坐标) + 输入设备状态(手指没反应时先看它)", cmd_tp),
    CLI_CMD("tplog", "<0|1>", "触摸边沿日志开关", cmd_tplog),
    CLI_CMD("tone", "[Hz] [ms] [音量%]",
            "耳机测试音(默认 440 2000 30; 第一次用小音量)" CLI_CONT
            "末尾加 fade <第几ms> <淡出毫秒>: 放到那儿时由混音器淡出后停(不联网, 核对停声淡出)", cmd_tone),
    CLI_CMD("audio", NULL, "音频链路状态", cmd_audio),
    CLI_CMD("dac", NULL, "读 DAC 寄存器", cmd_dac),
    CLI_CMD("vol", "<0-100>", "音量", cmd_vol),
    CLI_CMD("bl", "<0-100>", "亮度", cmd_bl),
    CLI_CMD("disp", "...", "显示直写排查(bars / solid / bl / off / on / cmd / ui)", cmd_disp),
    CLI_CMD("ls", "[目录]", "SD 卡目录", cmd_ls),
    CLI_CMD("sdretry", NULL, "重挂载", cmd_sdretry),
    CLI_CMD("sdprobe", NULL, "SD 卡自检(已挂载: 写读文件; 未挂载: 读卡座引脚电平)", cmd_sdprobe),
    CLI_CMD("sdrd", "<文件> [次数]", "SD 卡读测速", cmd_sdrd),
    CLI_CMD("sdtest", "[MB]", "SD 读写自检", cmd_sdtest),
    CLI_END
};
