/*
 * cli_capture.c —— 控制台命令: 截屏、控件树、录混音器的输出、抓压缩数据、注入触摸(约定见 cli_internal.h)
 *
 * 函数体 2026-11-29 从 cli.c 原样搬来(架构重构批次 F)。与拆分前的差别只有两处:
 *  - 处理函数的签名统一成 void f(char *arg), 不带参数的在开头 (void)arg;
 *  - base64 传输(缓冲、关日志、BEGIN / END 行、校验和)原来在 shot / rec / pgrab 三处各抄了一遍样板,
 *    收进 cli_xfer.c 的 cli_xfer_begin / data / end。送到电脑上的字节一个不变。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"              /* CONFIG_ESP_POD_MIXER_RATE: 录音的 WAV 头 */
#include "esp_timer.h"
#include "esp_lvgl_port.h"            /* 截屏、控件树: lvgl_port_lock */
#include "lvgl.h"                   /* 截屏: lv_snapshot_take(需要 CONFIG_LV_USE_SNAPSHOT) */

#include "cubecore.h"            /* cube_psram_static、cube_utf8_copy */
#include "audio_mixer.h"
#include "app_player.h"
#include "ui_port_esp.h"           /* ui_port_touch_inject */

#include "cli_internal.h"

/* ==================== 截屏(没有屏幕也能核对排版) ====================
 * 把 LVGL 当前画面截下来(RGB565 原始像素, 每行 w×2 字节), 经 cli_xfer 送出去; 电脑上用
 * tools/s31pod_console.py shot <文件.bmp> 收(它补上 BMP 文件头), 再用 tools/bmp2png.py 转成 PNG。 */
#define SHOT_MAX_W   460

static void cmd_shot(char *arg)
{
    (void)arg;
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
    if (!cli_xfer_ready()) {
        printf("  shot: 内存不够\n");
        lv_draw_buf_destroy(buf);
        return;
    }
    if (w <= 0 || h <= 0 || w > SHOT_MAX_W) {
        printf("  shot: 画面尺寸不对(%ld x %ld)\n", (long)w, (long)h);
        lv_draw_buf_destroy(buf);
        return;
    }
    char info[32];
    snprintf(info, sizeof(info), "%ld %ld", (long)w, (long)h);
    cli_xfer_begin("SHOT", info);
    int64_t t0 = esp_timer_get_time();
    for (int32_t y = 0; y < h; y++) {
        cli_xfer_data(buf->data + (size_t)y * (size_t)stride, (size_t)w * 2);
    }
    cli_xfer_end("SHOT");
    lv_draw_buf_destroy(buf);
    printf("  shot: %ld x %ld, %u 字节, %d 毫秒%s\n", (long)w, (long)h, (unsigned)((uint32_t)w * (uint32_t)h * 2),
           (int)((esp_timer_get_time() - t0) / 1000),
           cli_xfer_lost() != 0 ? "(有字节没发出去!)" : "");
}

/* ==================== 注入触摸(调界面) ==================== */

/* 注入被拒的原因: 输入设备没建起来(没有人取走注入), 或上一拍注入还没走完 */
static void inject_hint(esp_err_t err)
{
    if (err != ESP_ERR_INVALID_STATE) return;
    char diag[160];
    ui_port_touch_diag(diag, sizeof(diag));
    printf("  被拒: %s\n", diag);
}

static void cmd_tap(char *arg)
{
    int x = -1, y = -1;
    if (arg == NULL || sscanf(arg, "%d %d", &x, &y) != 2 || x < 0 || x >= 460 || y < 0 || y >= 460) {
        printf("  用法: tap <x> <y>   在这个点按一下(屏幕坐标 0..459)\n");
        return;
    }
    esp_err_t err = ui_port_touch_inject(x, y, x, y, 120);
    printf("  tap (%d, %d): %s\n", x, y, esp_err_to_name(err));
    inject_hint(err);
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
    esp_err_t err = ui_port_touch_inject(x0, y0, x1, y1, ms);
    printf("  drag (%d, %d) → (%d, %d) %d ms: %s\n", x0, y0, x1, y1, ms, esp_err_to_name(err));
    inject_hint(err);
}

/* ==================== 录混音器的输出(排障: "杂音"在哪一段) ====================
 * 把混音器送进 I2S 之前的数字样本录 N 秒(1 ~ 10), 存成 WAV(48k 立体声 16 位), 经 cli_xfer 送出。
 * 电脑上: tools/s31pod_console.py rec <文件.wav>。数字流干净而耳机里仍有杂音, 毛病就在 I2S / DAC / 供电这一段。 */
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

    char info[16];
    snprintf(info, sizeof(info), "%u", (unsigned)(44 + data));
    cli_xfer_begin("REC", info);
    int64_t t0 = esp_timer_get_time();
    cli_xfer_data(hdr, sizeof(hdr));
    cli_xfer_data(pcm, data);
    cli_xfer_end("REC");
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

static void cmd_pgrab(char *arg)
{
    (void)arg;
    const uint8_t *data = app_player_grab_data();
    size_t len = app_player_grab_len();
    if (data == NULL || len == 0) {
        printf("  pgrab: 还没有数据(先 `play grab on`, 再播一首)\n");
        return;
    }
    char info[16];
    snprintf(info, sizeof(info), "%u", (unsigned)len);
    cli_xfer_begin("GRAB", info);
    cli_xfer_data(data, len);
    cli_xfer_end("GRAB");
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

static void cmd_utree(char *arg)
{
    (void)arg;
    if (!lvgl_port_lock(pdMS_TO_TICKS(2000))) {
        printf("  utree: 拿不到 LVGL 锁\n");
        return;
    }
    lv_obj_t *scr = lv_screen_active();
    lv_obj_update_layout(scr);
    utree_dump(scr, 0);
    lvgl_port_unlock();
}

/* ==================== 整屏重绘的帧率(排障) ====================
 * 这块屏是全帧刷新: 任何一次重画都是整屏重绘 + 整帧走 QSPI 提交。做动画之前要知道它最多能到多少帧 ——
 * 每帧的时间 = 重绘(取决于页面上有多少控件)+ 传输(整帧 423KB, 取决于面板接口)。测法: 连续 invalidate 屏幕,
 * 用 LVGL 的刷新事件计帧: LV_EVENT_FLUSH_START ~ LV_EVENT_FLUSH_FINISH 包着端口层的 flush, 端口层在里面等整帧传完,
 * 所以这段时间就是传输耗时; 每帧剩下的就是重绘。测的是"当前显示的那一页"(先 `page xxx` 再测)。 */
static uint32_t s_fps_frames;
static int64_t  s_fps_xfer_us;
static int64_t  s_fps_t0;
static lv_timer_t *s_fps_timer;

static void fps_event_cb(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_RENDER_READY:  s_fps_frames++; break;
    case LV_EVENT_FLUSH_START:   s_fps_t0 = esp_timer_get_time(); break;
    case LV_EVENT_FLUSH_FINISH:  s_fps_xfer_us += esp_timer_get_time() - s_fps_t0; break;
    default: break;
    }
}

static void fps_invalidate_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    lv_obj_invalidate(lv_screen_active());
}

static void cmd_uifps(char *arg)
{
    int ms = (arg != NULL) ? atoi(arg) : 3000;
    if (ms < 500 || ms > 20000) {
        printf("  用法: uifps [毫秒=3000]   连续整屏重绘, 报每秒帧数与每帧耗时(500 ~ 20000; 测的是当前显示的那一页)\n");
        return;
    }
    if (!lvgl_port_lock(pdMS_TO_TICKS(2000))) {
        printf("  uifps: 拿不到 LVGL 锁\n");
        return;
    }
    lv_display_t *d = lv_display_get_default();
    s_fps_frames = 0;
    s_fps_xfer_us = 0;
    lv_display_add_event_cb(d, fps_event_cb, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(d, fps_event_cb, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(d, fps_event_cb, LV_EVENT_FLUSH_FINISH, NULL);
    s_fps_timer = lv_timer_create(fps_invalidate_cb, 1, NULL);
    lvgl_port_unlock();
    int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(ms));
    int64_t us = esp_timer_get_time() - t0;
    if (!lvgl_port_lock(pdMS_TO_TICKS(2000))) {
        printf("  uifps: 测完之后拿不到 LVGL 锁: 重绘停不下来, 临时定时器会一直跑到重启\n");
        return;
    }
    lv_timer_delete(s_fps_timer);
    lv_display_remove_event_cb_with_user_data(d, fps_event_cb, NULL);
    lvgl_port_unlock();
    if (s_fps_frames == 0) {
        printf("  uifps: %d 毫秒内一帧都没有(屏幕没起来, 或者熄屏中)\n", ms);
        return;
    }
    printf("  uifps: %d 毫秒内 %lu 帧 = %.1f 帧/秒; 每帧 %.2f 毫秒(重绘 %.2f + 传输 %.2f)\n", ms,
           (unsigned long)s_fps_frames, (double)s_fps_frames * 1e6 / (double)us, (double)us / s_fps_frames / 1000.0,
           ((double)us / s_fps_frames - (double)s_fps_xfer_us / s_fps_frames) / 1000.0,
           (double)s_fps_xfer_us / s_fps_frames / 1000.0);
    printf("  (每帧的传输时间是整帧 423KB 走 QSPI 的时间, 与页面内容无关; 重绘时间随页面上控件的多少变)\n");
}

/* ==================== 开机以来的帧耗时(排障) ====================
 * 界面锁一次最长被占多久 ≈ 最慢的一帧(刷一帧的全程持锁)。开机时建触摸输入设备要等这把锁, 等的上限必须比它长
 * (2026-12-01: 上限 100ms 撞上首绘超时, 整次开机没有触摸)。数字在 main/ui_port_display.c 里记, 从界面就绪起算 */
static void cmd_uistat(char *arg)
{
    (void)arg;
    ui_frame_stats_t st;
    ui_port_frame_stats(&st);
    if (st.frames == 0) {
        printf("  uistat: 还没有帧(屏幕没起来, 或一直在熄屏)\n");
        return;
    }
    printf("  uistat: %lu 帧 | 最慢 %lu ms(开机后 %lu ms 处) | 最近一帧 %lu ms\n",
           (unsigned long)st.frames, (unsigned long)st.max_ms, (unsigned long)st.max_at_ms,
           (unsigned long)st.last_ms);
    if (st.slow_count != 0) {
        printf("  超过 100ms 的帧共 %lu 帧(先出现的 %lu 帧: 耗时 ms @ 开机后 ms):\n   ",
               (unsigned long)st.slow_count, (unsigned long)st.slow_n);
        for (uint32_t i = 0; i < st.slow_n; i++) {
            printf(" %lu@%lu", (unsigned long)st.slow_ms[i], (unsigned long)st.slow_at[i]);
        }
        printf("\n");
    }
    printf("  (一帧 = 重绘 + 整帧传输, 全程持着界面锁; 等锁的超时要比最慢的一帧长)\n");
}

/* ==================== 命令表 ==================== */

const cli_cmd_t cli_capture_cmds[] = {
    CLI_CMD("shot", NULL, "截屏: 当前画面按 base64 送出(电脑上 tools/s31pod_console.py shot <文件.bmp>)", cmd_shot),
    CLI_CMD("utree", NULL,
            "当前页面的控件树(类名 / 坐标 / 大小 / 是否隐藏): 画面上少了东西时先看它", cmd_utree),
    CLI_CMD("rec", "[秒|get]",
            "开始录混音器的输出(1~10 秒, 立刻返回); rec get 录好后取回 WAV(电脑上 tools/s31pod_console.py rec <文件.wav>)",
            cmd_rec),
    CLI_CMD("pgrab", NULL,
            "把一首歌开头收到的 96KB 压缩数据送出(电脑上复现解码问题用: 先 play grab on 再播)", cmd_pgrab),
    CLI_CMD("tap", "<x> <y>", "注入一次点按", cmd_tap),
    CLI_CMD("drag", "<x0> <y0> <x1> <y1> [毫秒]", "注入一次拖动(没有手指也能调界面)", cmd_drag),
    CLI_CMD("uifps", "[毫秒]", "连续整屏重绘, 报每秒帧数与每帧耗时(测当前显示的那一页; 做动画之前先看它)", cmd_uifps),
    CLI_CMD("uistat", NULL, "开机以来的帧数与最慢的一帧(≈ 界面锁一次最长被占多久)", cmd_uistat),
    CLI_END
};
