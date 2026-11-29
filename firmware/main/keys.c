/*
 * keys.c —— 按键的产品语义(表见 keys.h)
 *
 * 事件在板级监测任务的栈上同步派发(20ms 节拍、内部 RAM 4KB): 这里只做"转给入口"和打日志。
 * 熄屏 / 亮屏要发面板命令并拿 LVGL 锁(ui_port_screen_off), 音量走 ui_ctl_volume_step。
 * 调音量的步进只有一个定义(KEY_VOL_STEP), 两边一对正负。
 */
#include "keys.h"

#include "esp_log.h"

#include "cubecore.h"
#include "pod_events.h"
#include "app_settings.h"
#include "ui_model.h"
#include "ui_port_esp.h"

static const char *TAG = "keys";

#define KEY_VOL_STEP 5

static void key_evt_cb(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (id != CUBE_EVT_KEY || data == NULL || len != sizeof(cube_key_evt_t)) return;
    const cube_key_evt_t *e = data;
    const bool power = (e->key == CUBE_KEY_POWER);
    if (e->act == CUBE_KEY_LONG_PRESS) {
        if (power) {
            /* 按住 1.5 秒时芯片通知; 再按住到 4 秒断电, 拦不住 —— 把没写的设置写下去 */
            ESP_LOGI(TAG, "power key held: saving settings before power-off%s",
                     app_settings_dirty() ? "" : " (nothing to save)");
            app_settings_save_now();
        } else {
            bool off = !ui_port_screen_off();
            ESP_LOGI(TAG, "bottom key long-press: screen %s", off ? "off" : "on");
            ui_port_set_screen_off(off);
        }
        return;
    }
    ui_ctl_volume_step(power ? +KEY_VOL_STEP : -KEY_VOL_STEP);
}

esp_err_t keys_start(void)
{
    esp_err_t err = cube_event_subscribe(key_evt_cb, NULL);
    if (err != ESP_OK) ESP_LOGE(TAG, "subscribe: %s", esp_err_to_name(err));
    return err;
}
