/*
 * main.c —— esp-pod 装配层(L5)
 *
 * 只负责模块初始化顺序与失败域策略(DESIGN.md §4.1), 不含业务逻辑。
 * 搬自 esp-cube main.c 的精简路径(2026-11-28 在 Pod 首板上走通), 去掉语音/AI/蓝牙/
 * 表情/电台; SD 改为开机即挂(后台任务)。
 *
 * 初始化顺序(关键约束, 都来自首板实测教训):
 *   1. NVS 最先(WiFi/凭据都依赖);
 *   2. drv_board(I2C0 系统总线 + PMIC/RTC) → app_board(开机时间兜底 + 按键/电源监测);
 *   3. 音频链路: drv_audio → mixer(混音任务 = 节拍源)→ 耳机放行;
 *   4. 网络(WiFi 栈先于显示: 它初始化时要大块连续内部 RAM, 放在显示后面启动会内存
 *      余量临界 —— esp-cube 2026-11-10 实机教训) → ui_model 后端 → 启动流程
 *      (没有凭据就在这里开配网窗口, 见 flow.c);
 *   5. 显示 → LVGL → 亮度 → 触摸(独立失败域: 屏幕异常不阻断音频; 没有屏幕时流程照常运行);
 *   6. SD 开机即挂(后台任务, 不阻塞上面的流程);
 *   7. CLI(排障通道, 创建失败只降级)。
 *
 * 失败域(沿用 esp-cube docs/06 §6 的三档):
 *   - 音频链路: 播放器的核心功能, 初始化失败 abort(混音任务起来之后才放行耳机);
 *   - 显示/网络/SD/板级服务/CLI: 独立失败域, 失败降级(日志 + 关闭该功能), 绝不 abort。
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"       /* lvgl_port_lock: 显示命令须与 LVGL 任务互斥 */

#include "cubecore.h"
#include "board_pins.h"
#include "nvs_flash.h"
#include "drv_board.h"
#include "drv_audio.h"
#include "drv_display.h"
#include "audio_mixer.h"
#include "app_net.h"
#include "app_board.h"
#include "app_storage.h"
#include "app_session.h"
#include "ncm_library.h"      /* 歌单服务与 ncm 任务(登录接口在 app_ncm.h, 装配层不用) */
#include "app_player.h"
#include "app_ui.h"

#include "cli.h"
#include "mem_budget.h"
#include "ui_port_esp.h"           /* ui_model.h 设备后端(本目录) */
#include "flow.h"                 /* 启动流程: 哪一页、何时开配网窗口(本目录) */
#include "app_settings.h"          /* 音量 / 亮度的保存(L2 组件) */
#include "keys.h"                 /* 按键的产品语义(本目录) */

static const char *TAG = "main";

static void log_largest_internal(const char *ckpt)
{
    ESP_LOGI(TAG, "mem ckpt %s: largest internal=%u dma=%u", ckpt,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}

static const char *reset_reason_name(void)
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "power-on";
        case ESP_RST_EXT:       return "external-pin";
        case ESP_RST_SW:        return "software";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "interrupt-wdt";
        case ESP_RST_TASK_WDT:  return "task-wdt";
        case ESP_RST_WDT:       return "other-wdt";
        case ESP_RST_DEEPSLEEP: return "deep-sleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        case ESP_RST_USB:       return "usb";
        case ESP_RST_JTAG:      return "jtag";
        case ESP_RST_EFUSE:     return "efuse-error";
        case ESP_RST_PWR_GLITCH: return "power-glitch";
        case ESP_RST_CPU_LOCKUP: return "cpu-lockup";
        case ESP_RST_UNKNOWN:
        default:                return "unknown";   /* 首板实测: 经 USB 控制线硬复位报的就是它 */
    }
}

static void app_banner(void)
{
    ESP_LOGI(TAG, "=================================================");
    ESP_LOGI(TAG, " esp-pod M0 skeleton  built " __DATE__ " " __TIME__
             "  reset=%s(%d)", reset_reason_name(), (int)esp_reset_reason());
    ESP_LOGI(TAG, " board: %s (%dMB Flash + %dMB PSRAM)", BOARD_NAME,
             BOARD_FLASH_SIZE_MB, BOARD_PSRAM_SIZE_MB);
    ESP_LOGI(TAG, " audio: %s -> %s | display: %dx%d QSPI CO5300", BOARD_AUDIO_DAC,
             BOARD_AUDIO_AMP, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    ESP_LOGI(TAG, "=================================================");
}

void app_main(void)
{
#if CONFIG_ESP_POD_CONSOLE_WAIT_MS > 0
    /* 调试选项(Kconfig, 默认 0): 复位后主机要重新枚举 USB-Serial/JTAG 才能再收日志,
     * 先等一会儿, 否则 app_main 最早的一段日志(板级外设探测等)抓不到 */
    ESP_LOGI(TAG, "console wait %dms (debug)", CONFIG_ESP_POD_CONSOLE_WAIT_MS);
    vTaskDelay(pdMS_TO_TICKS(CONFIG_ESP_POD_CONSOLE_WAIT_MS));
#endif
    app_banner();

    /* ---- 1. 公共设施: NVS 最先(WiFi 驱动/凭据/设置都依赖) ---- */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
    /* 时区先于一切时间使用者: RTC 里存的墙钟、日志、界面都按它 */
    setenv("TZ", CONFIG_ESP_POD_TZ, 1);
    tzset();
    /* 用户设置(音量、亮度; DESIGN.md §5.5): 读不出就告警、用默认值 */
    if (app_settings_init() != ESP_OK) {
        ESP_LOGW(TAG, "settings degraded: using defaults, changes will not be saved");
    }
    log_largest_internal("app_main");

    /* ---- 2. 板级系统外设(I2C0 系统总线 + PMIC/RTC; 须先于触摸共总线)
     * 独立失败域: 总线建不起来只降级(无电源键/电池/RTC/触摸), 绝不 abort ---- */
    if (drv_board_init() != ESP_OK) {
        ESP_LOGW(TAG, "board bus degraded: no PMIC/RTC/touch on this boot");
    }
    esp_err_t bserr = app_board_start();      /* 开机时间兜底 + 按键/电源监测任务 */
    if (bserr != ESP_OK) {
        ESP_LOGW(TAG, "board monitor degraded: %s", esp_err_to_name(bserr));
    }

    /* ---- 3. 音频链路(核心功能; 混音任务 = 全机节拍源) ---- */
    drv_audio_cfg_t acfg = {
        .sample_rate = CONFIG_ESP_POD_MIXER_RATE,
        .channels = 2,
    };
    ESP_ERROR_CHECK(drv_audio_init(&acfg));
    audio_mixer_cfg_t mcfg = {
        .sample_rate = CONFIG_ESP_POD_MIXER_RATE,
        .channels = 2,
    };
    ESP_ERROR_CHECK(audio_mixer_init(&mcfg));
    audio_mixer_set_master_volume(app_settings_volume());   /* 上次用的音量(没存过 = Kconfig 默认) */
    /* 混音任务先起, 成功后才放行耳机: 否则耳机里是未初始化的数据 */
    ESP_ERROR_CHECK(audio_mixer_start());
    ESP_ERROR_CHECK(drv_audio_pa_set(true));

    /* ---- 4. 网络: WiFi 栈(先于显示, 见文件头)。
     * NOT_FOUND = NVS 里没有凭据: 栈已起但不连, 由启动流程开配网窗口(DESIGN.md §5.1) ---- */
    esp_err_t nerr = app_net_start();
    if (nerr == ESP_OK) {
        ESP_LOGI(TAG, "wifi: connecting with stored credentials");
    } else if (nerr == ESP_ERR_NOT_FOUND) {
        ESP_LOGI(TAG, "wifi: no stored credentials");
    } else {
        ESP_LOGW(TAG, "wifi degraded: %s", esp_err_to_name(nerr));
    }
    /* 屏幕数据模型的后端(与显示是否成功无关: 流程和事件都要往里写), 然后启动流程 */
    ESP_ERROR_CHECK(ui_port_init());
    /* 按键语义(DESIGN.md §2): 订阅按键事件 → 调音量 / 熄屏亮屏 / 关机前保存。必须在 ui_port 之后 */
    esp_err_t kerr = keys_start();
    if (kerr != ESP_OK) {
        ESP_LOGW(TAG, "keys degraded: %s (buttons will do nothing)", esp_err_to_name(kerr));
    }
    /* 登录态(DESIGN.md §5.2): 订阅在 ui_port 之后, 首发的一条状态才有人接。
     * 联网之后才开始动作, 没网时只是等 */
    esp_err_t serr = app_session_start();
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "session degraded: %s", esp_err_to_name(serr));
    }
    esp_err_t ferr = flow_start();
    if (ferr != ESP_OK) {
        ESP_LOGE(TAG, "flow degraded: %s", esp_err_to_name(ferr));
    }
    /* 歌单缓存 + 取地址服务(DESIGN.md §5.3): 登录成功后自己载入"喜欢的音乐"。
     * 登录态的来源接到 app_session 上; 任务栈在 PSRAM, 读 NVS 的事都由登录态任务代做 */
    ncm_deps_t ndeps = {
        .get_cookie = app_session_cookie,
        .get_uid = app_session_uid,
        .logged_in = app_session_logged_in,
    };
    esp_err_t ncerr = app_ncm_start(&ndeps);
    if (ncerr != ESP_OK) {
        ESP_LOGE(TAG, "ncm degraded: %s", esp_err_to_name(ncerr));
    }
    /* 播放器(DESIGN.md §5.4): 混音器已在上面跑起来, 这里建它的网络音源和任务 */
    esp_err_t perr = app_player_start();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "player degraded: %s", esp_err_to_name(perr));
    }

    /* ---- 5. 显示(独立失败域) ---- */
    drv_display_cfg_t dcfg = {
        .pixel_clock_hz = CONFIG_ESP_POD_LCD_PIXEL_CLOCK_HZ,
        .h_res = CONFIG_ESP_POD_LCD_H_RES,
        .v_res = CONFIG_ESP_POD_LCD_V_RES,
    };
    esp_err_t derr = drv_display_init(&dcfg);
    if (derr != ESP_OK) {
        ESP_LOGE(TAG, "display init failed(%s): running headless", esp_err_to_name(derr));
    } else {
        app_ui_boot_cfg_t ucfg = {
            .io_handle = drv_display_get_io(),
            .panel_handle = drv_display_get_panel(),
            .h_res = CONFIG_ESP_POD_LCD_H_RES,
            .v_res = CONFIG_ESP_POD_LCD_V_RES,
            .lvgl_priority = CUBE_TASK_LVGL_PRIO,
            .lvgl_stack = CUBE_TASK_LVGL_STACK,
            .lvgl_core = CUBE_TASK_LVGL_CORE,
        };
        log_largest_internal("pre_ui");
        /* UI 为独立失败域: 失败不 abort 也不重试(esp-cube 实证: lvgl_port
         * 失败→deinit→re-init 路径会损坏 TLSF 堆)。降级无屏运行。 */
        esp_err_t uerr = app_ui_start(&ucfg);
        if (uerr != ESP_OK) {
            ESP_LOGE(TAG, "UI degraded (headless): %s", esp_err_to_name(uerr));
        } else {
            ui_port_ui_ready();                /* 从此数据模型里的字符串与 LVGL 任务互斥 */
            /* 亮度必须持 LVGL 锁: 此时 LVGL 任务已在同一 SPI 总线上刷屏, 不加锁并发发
             * 命令会撞坏 esp_lcd 面板 IO 的在途事务记账 —— S31 Pod 首板实测(esp-cube
             * 2026-11-28): 全功能镜像启动 200ms 后 "spi_master: polling can't get buslock"
             * → 非法指针 free → 重启循环; 精简镜像只是时序上没撞上。 */
            if (lvgl_port_lock(0)) {              /* 0 = 一直等 */
                drv_display_set_brightness(app_settings_brightness());   /* 上次用的亮度 */
                lvgl_port_unlock();
            } else {
                ESP_LOGW(TAG, "brightness: lvgl lock unavailable");
            }
            /* 触摸: 系统总线由 drv_board 持有; 失败降级 CLI */
            esp_err_t terr = ui_port_touch_start();
            if (terr != ESP_OK) {
                ESP_LOGW(TAG, "touch degraded: %s", esp_err_to_name(terr));
            }
        }
    }

    /* ---- 6. SD 卡: 开机即挂(后台任务; 无卡降级)。放在显示之后发起, 时序与 esp-cube
     * 首板上验证过的"显示先起、SD 后挂"一致 ---- */
    if (app_storage_init() != ESP_OK) {
        ESP_LOGW(TAG, "storage degraded: mount task not started");
    }

    /* ---- 7. 排障通道: CLI 创建失败降级不 abort ---- */
    if (cli_start() != ESP_OK) {
        ESP_LOGE(TAG, "cli degraded: no console");
    }

    ESP_LOGI(TAG, "startup complete, free heap=%u / psram=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    log_largest_internal("startup");
    mem_budget_audit("boot");   /* docs/内存预算表: 稳态水位对账(FAIL 只告警) */
}
