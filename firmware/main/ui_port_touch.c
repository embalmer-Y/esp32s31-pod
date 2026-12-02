/*
 * ui_port_touch.c —— 触摸输入设备 + 调试注入(内部约定见 ui_port_internal.h)
 *
 * 触摸轮询: 每 16ms 读一次 CST820, 喂给 LVGL 输入设备, 同时喂给页面层画跟随圆点。
 * 调试注入(控制台 `tap` / `drag`): 没有手指也能验证点击和滚动 —— 注入期间不读触摸芯片, 按给定的轨迹报点。
 * 熄屏时不碰触摸芯片, 调试注入也丢掉(状态在 main/ui_port_display.c)。
 *
 * 输入设备要"建起来"才算触摸可用(2026-12-01 的教训): 建它要拿 LVGL 锁。原来只等 100ms, 等不到就悄悄返回 ——
 * 界面照常刷、按键照常用, 只是整个这一次开机都没有触摸(用户冷启动后遇到; 我更早也遇到一次, 当时误判成"只影响调试注入")。
 * 主页换成抖动画布之后一帧要 70ms 上下, 首绘更慢, 开机时恰好撞上就会超时。现在: 等得够久; 还不行由看门狗每 2 秒接着试;
 * 建起来之后也盯着"读取回调还在不在跑", 停了就补(设备没了就重建、定时器被暂停就恢复)。`tp` 命令能看到这些状态。
 */
#include "ui_port_internal.h"

#include <stdio.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cubecore.h"
#include "app_ui.h"
#include "drv_touch.h"
#include "drv_board.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

#include "ui_port_esp.h"

static const char *TAG = "uiport";

#define TP_READ_PERIOD_MS   16          /* 输入设备的读取周期(~60Hz 跟手) */
#define TP_CHIP_TRIES       3           /* 触摸芯片上电复位后读型号: 最多试这么多次 */
#define TP_ATTACH_WAIT_MS   2000        /* 建输入设备等 LVGL 锁的上限: 一帧首绘再慢也够 */
#define TP_WATCHDOG_US      (2 * 1000 * 1000)   /* 看门狗周期 */
#define TP_READ_STALE_MS    1000        /* 读取回调超过这么久没跑 = 停了 */
#define TP_STALE_WARN_MS    5000        /* 停了这么久又没东西可修: 报一次 */

/* ================= 触摸(LVGL pointer indev; 轮询读数) ================= */
static esp_lcd_touch_handle_t s_tp;
static lv_indev_t *s_indev;                 /* LVGL 输入设备; NULL = 还没建起来 */
static int16_t s_last_x, s_last_y;
static bool s_tp_down;
static volatile bool s_tp_log = true;      /* 按下/松开边沿日志(首板校准期常开, M4 关) */
static uint32_t s_tp_read_fail;            /* I2C 读失败累计 */

/* 读取回调的活跃度(看门狗用): tp_read_cb 在 LVGL 任务里跑, 这里在 esp_timer 任务里读。
 * 只用 32 位、按无符号差比较, 回绕也安全 */
static volatile uint32_t s_read_count;
static volatile uint32_t s_last_read_ms;

static esp_timer_handle_t s_watchdog;
static uint32_t s_stale_since_ms;          /* 0 = 没在停 */
static bool     s_stale_warned;
static uint32_t s_attach_fail;             /* 看门狗连续拿不到锁的次数(日志限频用) */

/* ---- 调试: 注入触摸(CLI `tap` / `drag`)。没有手指也能验证点击和滚动: 注入期间 tp_read_cb 不读
 * 触摸芯片, 按这里给的轨迹报点(dur_ms 内从 (x0, y0) 匀速移到 (x1, y1), 然后松开; 点一下就是
 * 起终点相同), 每一拍同样交给页面层(与真实触摸同一个入口)。只许一拍注入: 上一个还没走完就拒绝 ---- */
static struct {
    volatile bool on;
    int64_t t0_us;
    int     dur_ms;
    int     x0, y0, x1, y1;
} s_inject;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool reads_stale(void)
{
    return (uint32_t)(now_ms() - s_last_read_ms) > TP_READ_STALE_MS;
}

static void tp_read_cb(lv_indev_t *indev, lv_indev_data_t *data);

/* 持 LVGL 锁调用。输入设备没建就建; 建过但被停了(定时器被暂停)就恢复 —— 幂等, 看门狗每次都走这里。
 * via = 谁调的("boot" / "watchdog"), 只用于日志 */
static void indev_attach(uint32_t waited_ms, const char *via)
{
    if (s_indev == NULL) {
        lv_indev_t *in = lv_indev_create();
        if (in == NULL) {
            ESP_LOGE(TAG, "touch indev: create failed");
            return;
        }
        lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(in, tp_read_cb);
        lv_indev_set_display(in, lv_display_get_default());
        lv_indev_set_mode(in, LV_INDEV_MODE_TIMER);
        lv_timer_set_period(lv_indev_get_read_timer(in), TP_READ_PERIOD_MS);
        s_indev = in;
        s_read_count = 0;
        s_last_read_ms = 0;
        ESP_LOGI(TAG, "touch indev up (%s; waited %u ms for LVGL lock)", via, (unsigned)waited_ms);
    } else {
        lv_indev_enable(s_indev, true);
        lv_timer_t *t = lv_indev_get_read_timer(s_indev);
        if (t != NULL && lv_timer_get_paused(t)) {
            lv_timer_resume(t);
            ESP_LOGW(TAG, "touch indev read timer was paused: resumed (%s)", via);
        }
    }
}

/* 拿锁、调 indev_attach、放锁。ticks 是等锁的拍数(这里不传 0: lvgl_port_lock 把 0 当成"一直等")。
 * 返回 ESP_ERR_TIMEOUT = 锁被占着, 什么都没做 */
static esp_err_t indev_try_attach(TickType_t ticks, const char *via)
{
    int64_t t0 = esp_timer_get_time();
    if (!ui_lvgl_lock(ticks)) return ESP_ERR_TIMEOUT;
    indev_attach((uint32_t)((esp_timer_get_time() - t0) / 1000), via);
    ui_lvgl_unlock();
    return ESP_OK;
}

static void watchdog_cb(void *arg)
{
    (void)arg;
    if (s_indev == NULL) {
        /* 开机时没建成: 接着试。锁正被占就不在这里等, 下一拍再看 */
        esp_err_t err = indev_try_attach(pdMS_TO_TICKS(1), "watchdog");
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "touch indev was missing for %u watchdog tries: created", (unsigned)s_attach_fail);
            s_attach_fail = 0;
        } else if (cube_log_every_n(++s_attach_fail, 60)) {   /* 第 60 次、120 次(约每 2 分钟) */
            ESP_LOGW(TAG, "touch indev still waiting for LVGL lock (%u tries)", (unsigned)s_attach_fail);
        }
        return;
    }
    if (!reads_stale()) {
        s_stale_since_ms = 0;
        s_stale_warned = false;
        return;
    }
    if (ui_port_screen_off()) return;      /* 熄屏: LVGL 的节拍停着, 不读是对的 */
    if (indev_try_attach(pdMS_TO_TICKS(1), "watchdog") != ESP_OK) return;   /* 锁一直被占(比如排障命令在传东西): 下一拍再看 */
    /* 走到这里: 设备在、没被暂停, 却没有读 —— LVGL 的节拍停着(排障命令 disp off), 或锁长时间被占 */
    uint32_t now = now_ms();
    if (s_stale_since_ms == 0) {
        s_stale_since_ms = now;
    } else if (!s_stale_warned && now - s_stale_since_ms > TP_STALE_WARN_MS) {
        s_stale_warned = true;
        ESP_LOGW(TAG, "touch indev exists but its read callback has not run for %u ms (LVGL timers stopped?)",
                 (unsigned)(now - s_last_read_ms));
    }
}

/* 在 LVGL 任务上下文、持 LVGL 锁时被调用(esp_lvgl_port 的任务循环) */
static void tp_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    s_read_count++;
    s_last_read_ms = now_ms();
    /* 熄屏: 不碰触摸芯片; 熄屏前按住的那一下也不许在亮屏后接着走。
     * 调试注入(tap / drag)同理丢掉: 否则亮屏后第一拍会把它当成一次点按 */
    if (ui_port_screen_off()) {
        s_inject.on = false;
        if (s_tp_down) {
            s_tp_down = false;
            app_ui_touch(false, s_last_x, s_last_y);
        }
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (s_inject.on) {
        /* 与真实触摸同一条路: 每一拍也交给页面层(左滑返回的手势靠这个; 2026-11-30 之前注入是旁路的, 手势收不到) */
        int ms = (int)((esp_timer_get_time() - s_inject.t0_us) / 1000);
        if (ms >= s_inject.dur_ms) {
            s_inject.on = false;
            data->state = LV_INDEV_STATE_RELEASED;
            data->point.x = (int16_t)s_inject.x1;
            data->point.y = (int16_t)s_inject.y1;
            app_ui_touch(false, s_inject.x1, s_inject.y1);
            return;
        }
        data->point.x = (int16_t)(s_inject.x0 + (s_inject.x1 - s_inject.x0) * ms / s_inject.dur_ms);
        data->point.y = (int16_t)(s_inject.y0 + (s_inject.y1 - s_inject.y0) * ms / s_inject.dur_ms);
        data->state = LV_INDEV_STATE_PRESSED;
        app_ui_touch(true, data->point.x, data->point.y);
        return;
    }
    if (s_tp == NULL) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    /* ① 读芯片。失败时按"松开"处理 —— 不沿用上一次的触点(否则 I2C 一出错触点就卡住) */
    esp_err_t err = esp_lcd_touch_read_data(s_tp);
    if (err != ESP_OK) {
        s_tp_read_fail++;
        if (cube_log_every_n(s_tp_read_fail, 500)) {      /* 第 1 次和之后每 500 次 */
            ESP_LOGW(TAG, "touch read failed (%s, %u times)", esp_err_to_name(err),
                     (unsigned)s_tp_read_fail);
        }
        if (s_tp_down) {
            s_tp_down = false;
            app_ui_touch(false, s_last_x, s_last_y);
        }
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    /* 原始坐标(方向变换前), 只用于校准日志 */
    uint16_t raw_x = 0, raw_y = 0;
    portENTER_CRITICAL(&s_tp->data.lock);
    if (s_tp->data.points > 0) {
        raw_x = s_tp->data.coords[0].x;
        raw_y = s_tp->data.coords[0].y;
    }
    portEXIT_CRITICAL(&s_tp->data.lock);

    /* ② 变换后的屏幕坐标(esp_lcd_touch 按 BOARD_TP_* 做软件方向变换) */
    esp_lcd_touch_point_data_t pt[1];
    uint8_t n = 0;
    bool pressed = esp_lcd_touch_get_data(s_tp, pt, &n, 1) == ESP_OK && n > 0;
    if (pressed) {
        s_last_x = (int16_t)pt[0].x;
        s_last_y = (int16_t)pt[0].y;
    }
    if (pressed != s_tp_down) {
        s_tp_down = pressed;
        if (s_tp_log) {
            if (pressed) {
                ESP_LOGI(TAG, "TP down raw=(%u,%u) -> screen=(%d,%d)", (unsigned)raw_x,
                         (unsigned)raw_y, (int)s_last_x, (int)s_last_y);
            } else {
                /* 松开时芯片不报坐标(raw 无意义), 只打最后按住的位置 */
                ESP_LOGI(TAG, "TP up last=(%d,%d)", (int)s_last_x, (int)s_last_y);
            }
        }
        /* 边沿才喂页面层: 松开时用最后按住的坐标画留痕点 */
        app_ui_touch(pressed, s_last_x, s_last_y);
    } else if (pressed) {
        app_ui_touch(true, s_last_x, s_last_y);   /* 按住拖动: 每拍更新圆点 */
    }
    data->point.x = s_last_x;
    data->point.y = s_last_y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t ui_port_touch_start(void)
{
    if (s_watchdog == NULL) {
        const esp_timer_create_args_t ta = {
            .callback = watchdog_cb,
            .name = "tp_watchdog",
        };
        esp_err_t err = esp_timer_create(&ta, &s_watchdog);
        if (err != ESP_OK) return err;
    }

    /* 系统总线由 drv_board 持有(PMIC/RTC 同线)。芯片是硬件复位后读型号, 失败(比如冷启动时还没醒)隔一会儿再试 */
    esp_err_t err = ESP_OK;
    for (int i = 0; i < TP_CHIP_TRIES; i++) {
        err = drv_touch_start(drv_board_i2c_bus());
        if (err == ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch degraded: %s", esp_err_to_name(err));
        return err;                          /* UI 无触摸仍完整(CLI 通道) */
    }
    s_tp = drv_touch_handle();

    /* 输入设备: 开机时 LVGL 锁可能正被一帧首绘占着(几十到一百多毫秒), 等得够久; 还拿不到不算失败,
     * 看门狗每 2 秒接着试, 建成为止 */
    err = indev_try_attach(pdMS_TO_TICKS(TP_ATTACH_WAIT_MS), "boot");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch indev: LVGL lock busy for %d ms, will keep trying", TP_ATTACH_WAIT_MS);
        s_attach_fail = 1;
    }
    return esp_timer_start_periodic(s_watchdog, TP_WATCHDOG_US);
}

/* ---- CLI 排障 ---- */
esp_err_t ui_port_touch_sample(drv_touch_sample_t *out)
{
    return drv_touch_sample(out);
}

void ui_port_touch_diag(char *buf, size_t cap)
{
    uint32_t count = s_read_count;
    uint32_t ago = (uint32_t)(now_ms() - s_last_read_ms);
    snprintf(buf, cap, "输入设备: %s | 读回调 %lu 次(最近一次 %lu ms 前) | 注入: %s",
             s_indev != NULL ? "已建" : "未建(看开机日志 touch indev / touch degraded)",
             (unsigned long)count, count != 0 ? (unsigned long)ago : 0, s_inject.on ? "进行中" : "空闲");
}

void ui_port_touch_log(bool on)
{
    s_tp_log = on;
}

bool ui_port_touch_log_enabled(void)
{
    return s_tp_log;
}

uint32_t ui_port_touch_fail_count(void)
{
    return s_tp_read_fail;
}

esp_err_t ui_port_touch_inject(int x0, int y0, int x1, int y1, int dur_ms)
{
    /* 输入设备没建起来时注入没有任何人会取走: 直接拒 */
    if (s_tp == NULL || s_indev == NULL) return ESP_ERR_INVALID_STATE;
    if (dur_ms < 50) dur_ms = 50;
    if (dur_ms > 5000) dur_ms = 5000;
    if (s_inject.on) return ESP_ERR_INVALID_STATE;
    s_inject.x0 = x0;
    s_inject.y0 = y0;
    s_inject.x1 = x1;
    s_inject.y1 = y1;
    s_inject.dur_ms = dur_ms;
    s_inject.t0_us = esp_timer_get_time();
    s_inject.on = true;                     /* tp_read_cb 在 LVGL 任务里读 */
    return ESP_OK;
}
