/*
 * ui_port_touch.c —— 触摸输入设备 + 调试注入(内部约定见 ui_port_internal.h)
 *
 * 触摸轮询: 每 16ms 读一次 CST820, 喂给 LVGL 输入设备, 同时喂给页面层画跟随圆点。
 * 调试注入(控制台 `tap` / `drag`): 没有手指也能验证点击和滚动 —— 注入期间不读触摸芯片, 按给定的轨迹报点。
 * 熄屏时不碰触摸芯片, 调试注入也丢掉(状态在 main/ui_port_display.c)。
 */
#include "ui_port_internal.h"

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

/* ================= 触摸(LVGL pointer indev; 轮询读数) ================= */
static esp_lcd_touch_handle_t s_tp;
static int16_t s_last_x, s_last_y;
static bool s_tp_down;
static volatile bool s_tp_log = true;      /* 按下/松开边沿日志(首板校准期常开, M4 关) */
static uint32_t s_tp_read_fail;            /* I2C 读失败累计 */

/* ---- 调试: 注入触摸(CLI `tap` / `drag`)。没有手指也能验证点击和滚动: 注入期间 tp_read_cb 不读
 * 触摸芯片, 按这里给的轨迹报点(dur_ms 内从 (x0, y0) 匀速移到 (x1, y1), 然后松开; 点一下就是
 * 起终点相同), 每一拍同样交给页面层(与真实触摸同一个入口)。只许一拍注入: 上一个还没走完就拒绝 ---- */
static struct {
    volatile bool on;
    int64_t t0_us;
    int     dur_ms;
    int     x0, y0, x1, y1;
} s_inject;

esp_err_t ui_port_touch_inject(int x0, int y0, int x1, int y1, int dur_ms)
{
    if (s_tp == NULL) return ESP_ERR_INVALID_STATE;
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

/* 在 LVGL 任务上下文、持 LVGL 锁时被调用(esp_lvgl_port 的任务循环) */
static void tp_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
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
    /* 系统总线由 drv_board 持有(PMIC/RTC 同线) */
    esp_err_t err = drv_touch_start(drv_board_i2c_bus());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch degraded: %s", esp_err_to_name(err));
        return err;                          /* UI 无触摸仍完整(CLI 通道) */
    }
    s_tp = drv_touch_handle();
    if (!ui_lvgl_lock(100)) return ESP_ERR_TIMEOUT;
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, tp_read_cb);
    lv_indev_set_display(in, lv_display_get_default());
    lv_indev_set_mode(in, LV_INDEV_MODE_TIMER);
    lv_timer_set_period(lv_indev_get_read_timer(in), 16);  /* ~60Hz 跟手 */
    ui_lvgl_unlock();
    ESP_LOGI(TAG, "touch indev up");
    return ESP_OK;
}

/* ---- CLI 排障: 立即读一拍; 边沿日志开关 ---- */
esp_err_t ui_port_touch_sample(drv_touch_sample_t *out)
{
    return drv_touch_sample(out);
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
