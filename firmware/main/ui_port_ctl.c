/*
 * ui_port_ctl.c —— ui_model.h 契约里的控制请求 ui_ctl_*: 转给各模块(内部约定见 ui_port_internal.h)
 *
 * 页面在 LVGL 任务里被点了一下 → 走这里 → 请对应的模块办事(都是各模块的公开接口, 请求进了它自己的队列就返回;
 * 真正做的是它的任务)。这一层不做产品决定(那是 main/shell.c 的事), 只有两处"顺手":
 *   - 音量: 生效 + 记下来(延迟落盘)+ 让提示条弹出来 —— 调音量的唯一入口, 按键 / 控制台 / 将来的音量条都走它;
 *   - 亮度: 面板命令与 LVGL 刷屏共用 SPI 总线, 要持 LVGL 锁; 成功才记下来。
 */
#include "ui_port_internal.h"

#include <stddef.h>
#include <string.h>
#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cubecore.h"
#include "audio_mixer.h"
#include "app_settings.h"
#include "app_session.h"
#include "ncm_library.h"
#include "app_player.h"
#include "drv_display.h"

#include "ui_port_esp.h"

/* 界面契约里的"歌单源"和歌单服务里的是同一套数值(页面把 ui_source_t 原样传过来) */
#define SAME_NUM(a, b) ((int)(a) == (int)(b))      /* 转成 int 比: 不同枚举类型直接比较会被警告 */
_Static_assert(SAME_NUM(UI_SRC_DAILY, NCM_SRC_DAILY) && SAME_NUM(UI_SRC_HOT, NCM_SRC_HOT) &&
               SAME_NUM(UI_SRC_LIKED, NCM_SRC_LIKED) && SAME_NUM(UI_SRC_COUNT, NCM_SRC_COUNT),
               "ui_source_t 与 ncm_source_t 的数值必须一致");
#undef SAME_NUM
/* 歌词的一行: 契约里的和歌单服务里的字段、顺序、大小都一样, 所以能整行拷 */
_Static_assert(sizeof(ui_lyric_line_t) == sizeof(ncm_lyric_line_t) &&
               offsetof(ui_lyric_line_t, time_ms) == offsetof(ncm_lyric_line_t, time_ms) &&
               offsetof(ui_lyric_line_t, text) == offsetof(ncm_lyric_line_t, text) &&
               sizeof(((ui_lyric_line_t *)0)->text) == NCM_LYRIC_TEXT_MAX,
               "ui_lyric_line_t 与 ncm_lyric_line_t 必须同形");
static const char *TAG = "uiport";

/* 调音量的唯一入口(按键 / 控制台 / 将来的音量条都走这里): 生效 + 记下来(延迟落盘)+ 让提示条弹出来。
 * hint = 这次要不要弹音量提示(熄屏时不弹) */
static void apply_volume(int percent, bool hint)
{
    percent = cube_clamp(percent, 0, 100);
    audio_mixer_set_master_volume(percent);
    app_settings_set_volume(percent);
    if (hint) s_model.hint.volume_seq++;
}

void ui_ctl_set_volume(int percent)
{
    apply_volume(percent, true);
}

void ui_ctl_volume_step(int delta)
{
    apply_volume(audio_mixer_get_master_volume() + delta, !ui_port_screen_off());
}

/* 亮度: 面板命令与 LVGL 刷屏共用 SPI 总线, 必须持 LVGL 锁(esp_lvgl_port 的锁是递归
 * 互斥量, 在 LVGL 任务自己的回调里再锁一次不死锁) */
void ui_ctl_set_brightness(int percent)
{
    percent = cube_clamp(percent, 0, 100);
    if (ui_lvgl_lock(pdMS_TO_TICKS(500))) {
        esp_err_t err = drv_display_set_brightness(percent);
        ui_lvgl_unlock();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "brightness: %s", esp_err_to_name(err));
            return;
        }
        s_model.sys.brightness = percent;
        app_settings_set_brightness(percent);
    } else {
        ESP_LOGW(TAG, "brightness: lvgl lock timeout");
    }
}

/* 用户点了"刷新二维码"(LVGL 任务里被调): 转给登录态任务 */
void ui_ctl_login_refresh(void)
{
    app_session_refresh_qr();
}

/* ---- M3: 歌单 / 播放 ---- */

/* 页面在 LVGL 任务里按序号要一首歌(整首拷贝, 不留指针) */
bool ui_ctl_lib_row_ex(ui_source_t src, int index, ui_lib_row_t *out)
{
    /* 三个歌单源都有数据(我喜欢的音乐 / 每日推荐 / 热门歌曲) */
    if (out == NULL || src >= UI_SRC_COUNT || index < 0) return false;
    memset(out, 0, sizeof(*out));
    ncm_song_info_t s;
    if (!app_ncm_src_song_copy((ncm_source_t)src, (size_t)index, &s)) return false;
    out->valid = true;
    /* 播不了 = 服务器说了这个账号没权限(st / pl), 或者播放器试过取不到地址。没拿到可播性
     * 信息的先按能播显示, 以取地址的结果为准 */
    out->unplayable = s.priv_known && !s.playable;
    copy_str(out->name, sizeof(out->name), s.name);
    copy_str(out->artist, sizeof(out->artist), s.artist);
    out->duration_ms = s.duration_ms;
    return true;
}

bool ui_ctl_lib_row(int index, ui_lib_row_t *out)
{
    return ui_ctl_lib_row_ex(UI_SRC_LIKED, index, out);
}

void ui_ctl_load_source(ui_source_t src)
{
    if (src >= UI_SRC_COUNT) return;
    /* 歌单服务自己判断: 已经有了(或在载入)就不动, 出过错、还没载入过才载入 */
    esp_err_t err = app_ncm_load_source((ncm_source_t)src);
    if (err != ESP_OK) ESP_LOGW(TAG, "load source %d: %s", (int)src, esp_err_to_name(err));
}

void ui_ctl_play_ex(ui_source_t src, int index)
{
    if (src >= UI_SRC_COUNT) return;
    esp_err_t err = app_player_play_ex((ncm_source_t)src, index);
    if (err != ESP_OK) ESP_LOGW(TAG, "play #%d in source %d: %s", index, (int)src, esp_err_to_name(err));
}

void ui_ctl_play(int index)
{
    esp_err_t err = app_player_play(index);
    if (err != ESP_OK) ESP_LOGW(TAG, "play %d: %s", index, esp_err_to_name(err));
}

void ui_ctl_prev(void)
{
    app_player_prev();
}

/* ---- 歌词: 转给歌单服务(它只缓存最近问过的那一首; 歌词的来龙去脉在 ui_port_model.c) ---- */
uint16_t ui_ctl_lyric_copy_times(uint64_t song_id, uint32_t *out, uint16_t cap)
{
    return app_ncm_lyric_copy_times(song_id, out, cap);
}

bool ui_ctl_lyric_line(uint64_t song_id, uint16_t idx, ui_lyric_line_t *out)
{
    /* 两个结构同形(下面有编译期核对): 整行拷过来 */
    ncm_lyric_line_t line;
    if (!app_ncm_lyric_line(song_id, idx, &line)) return false;
    *out = *(ui_lyric_line_t *)&line;
    return true;
}

void ui_ctl_toggle(void)
{
    app_player_toggle();
}

void ui_ctl_next(void)
{
    app_player_next();
}
