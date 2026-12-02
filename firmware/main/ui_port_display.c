/*
 * ui_port_display.c —— 熄屏 / 亮屏、界面锁的统一封装(内部约定见 ui_port_internal.h)
 *
 * 熄屏 = 面板关显示(28h)+ 停 LVGL 的节拍: 不再刷屏, 触摸轮询也不再跑(tp_read_cb 还挡一道)。
 * 播放、网络、数据模型照常更新; 亮屏后整屏重画, 看到的就是最新的状态。
 * 面板命令与 LVGL 刷屏共用总线, 所以要拿 LVGL 锁(调用方在板级监测任务上, 与 LVGL 任务同优先级, 等得到)。
 *
 * "LVGL 已启动"的标志也在这里: 它决定界面锁要不要真拿(ui_port_ui_ready 由 main 在 app_ui_start 成功后调一次)。
 * 另外记着开机以来每一帧的耗时(≈ 界面锁一次最长被占多久; `uistat` 命令看)。
 */
#include "ui_port_internal.h"

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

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
static void frame_evt_cb(lv_event_t *e);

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
    /* 帧耗时统计从现在开始记(头一两帧在它之前, 不计) */
    if (lvgl_port_lock(pdMS_TO_TICKS(2000))) {
        lv_display_t *d = lv_display_get_default();
        lv_display_add_event_cb(d, frame_evt_cb, LV_EVENT_RENDER_START, NULL);
        lv_display_add_event_cb(d, frame_evt_cb, LV_EVENT_RENDER_READY, NULL);
        lvgl_port_unlock();
    }
}

/* ==================== 帧耗时统计(排障) ====================
 * LVGL 刷一帧的全程都持着界面锁(端口层在 flush 里等整帧传完), 所以"最慢的一帧"≈"界面锁一次最长被占多久"。
 * 谁要等这个锁(开机时建触摸输入设备、截屏、控件树), 等的上限得比它长 —— `uistat` 命令看这组数。
 * 事件回调在 LVGL 任务里跑, 这里只记时间 */
static volatile uint32_t s_frame_count;
static volatile int64_t  s_frame_t0_us;
static volatile uint32_t s_frame_max_ms;
static volatile uint32_t s_frame_max_at_ms;
static volatile uint32_t s_frame_last_ms;

/* 慢帧清单: 超过 UI_FRAME_SLOW_MS 的帧记下(耗时, 开机后多久), 最多记 UI_FRAME_SLOW_N 条 —— 看开机头几秒里
 * 哪些帧会让等锁的人超时 */
#define UI_FRAME_SLOW_MS   100
#define UI_FRAME_SLOW_N    12
static volatile uint32_t s_slow_ms[UI_FRAME_SLOW_N];
static volatile uint32_t s_slow_at[UI_FRAME_SLOW_N];
static volatile uint32_t s_slow_count;

static void frame_evt_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int64_t now = esp_timer_get_time();
    if (code == LV_EVENT_RENDER_START) {
        s_frame_t0_us = now;
        return;
    }
    if (code != LV_EVENT_RENDER_READY) return;
    uint32_t ms = (uint32_t)((now - s_frame_t0_us) / 1000);
    s_frame_count++;
    s_frame_last_ms = ms;
    if (ms > s_frame_max_ms) {
        s_frame_max_ms = ms;
        s_frame_max_at_ms = esp_log_timestamp();     /* 与日志行的时间戳同一个基准, 方便对着开机日志看 */
    }
    if (ms > UI_FRAME_SLOW_MS && s_slow_count < UI_FRAME_SLOW_N) {
        s_slow_ms[s_slow_count] = ms;
        s_slow_at[s_slow_count] = esp_log_timestamp();
    }
    if (ms > UI_FRAME_SLOW_MS) s_slow_count++;
}

void ui_port_frame_stats(ui_frame_stats_t *out)
{
    if (out == NULL) return;
    out->frames = s_frame_count;
    out->max_ms = s_frame_max_ms;
    out->max_at_ms = s_frame_max_at_ms;
    out->last_ms = s_frame_last_ms;
    out->slow_count = s_slow_count;
    uint32_t n = s_slow_count < UI_FRAME_SLOW_N ? s_slow_count : UI_FRAME_SLOW_N;
    for (uint32_t i = 0; i < n; i++) {
        out->slow_ms[i] = s_slow_ms[i];
        out->slow_at[i] = s_slow_at[i];
    }
    out->slow_n = n;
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
