/*
 * ui_port_display.c —— 熄屏 / 亮屏、界面锁的统一封装(内部约定见 ui_port_internal.h)
 *
 * 熄屏 = 面板关显示(28h)+ 停 LVGL 的节拍: 不再刷屏, 触摸轮询也不再跑(tp_read_cb 还挡一道)。
 * 播放、网络、数据模型照常更新; 亮屏后整屏重画, 看到的就是最新的状态。
 * 面板命令与 LVGL 刷屏共用总线, 所以要拿 LVGL 锁(调用方在板级监测任务上, 与 LVGL 任务同优先级, 等得到)。
 *
 * "LVGL 已启动"的标志也在这里: 它决定界面锁要不要真拿(ui_port_ui_ready 由 main 在 app_ui_start 成功后调一次)。
 */
#include "ui_port_internal.h"

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "drv_display.h"
#include "app_ui.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

#include "ui_port_esp.h"

static const char *TAG = "uiport";

static volatile bool s_ui_ready;           /* LVGL 已启动: 之后写字符串要持锁 */
static volatile bool s_screen_off;         /* 熄屏中: 不刷屏、不碰触摸 */

#define SCREEN_ON_SETTLE_MS 50             /* 开显示之后等这么久再整屏重画(面板要一点时间才收像素) */

static esp_err_t screen_apply(bool off);

/* ---- 界面锁 ---- */
bool ui_model_lock(TickType_t ticks)
{
    return !s_ui_ready || lvgl_port_lock(ticks);
}

void ui_model_unlock(void)
{
    if (s_ui_ready) lvgl_port_unlock();
}

bool ui_lvgl_lock(TickType_t ticks)
{
    return lvgl_port_lock(ticks);
}

void ui_lvgl_unlock(void)
{
    lvgl_port_unlock();
}

/* ---- UI 就绪(main 在 app_ui_start 成功后调一次) ---- */
void ui_port_ui_ready(void)
{
    s_ui_ready = true;
    if (s_screen_off) screen_apply(true);      /* 屏幕还没起来时就请求过熄屏: 现在补上 */
}

/* ==================== 熄屏 / 亮屏 ==================== */

/* 调用方不持锁: 本函数自己拿锁。LVGL 没起来(无屏运行)时面板还没初始化, 返回错误 */
static esp_err_t screen_apply(bool off)
{
    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGW(TAG, "screen %s: lvgl lock timeout", off ? "off" : "on");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = drv_display_sleep(off);
    if (err == ESP_OK && s_ui_ready) {
        if (off) {
            lvgl_port_stop();                 /* 已停时返回 INVALID_STATE(排障命令 disp 也会停它), 无妨 */
        } else {
            esp_err_t rerr = lvgl_port_resume();
            if (rerr != ESP_OK && rerr != ESP_ERR_INVALID_STATE) err = rerr;
        }
    }
    lvgl_port_unlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "screen %s: %s", off ? "off" : "on", esp_err_to_name(err));
        return err;
    }
    if (!off) {
        /* 开显示后面板要一点时间才收像素: 等一下再整屏重画, 并让页面马上读一遍数据模型 */
        vTaskDelay(pdMS_TO_TICKS(SCREEN_ON_SETTLE_MS));
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            lv_obj_invalidate(lv_screen_active());
            app_ui_refresh();
            lvgl_port_unlock();
        }
    }
    ESP_LOGI(TAG, "screen %s", off ? "off" : "on");
    return ESP_OK;
}

void ui_port_set_screen_off(bool off)
{
    if (off == s_screen_off) return;
    s_screen_off = off;                       /* 先挡住触摸 */
    if (screen_apply(off) != ESP_OK) s_screen_off = !off;   /* 没做成: 状态退回去 */
}

bool ui_port_screen_off(void)
{
    return s_screen_off;
}
