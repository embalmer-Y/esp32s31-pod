/*
 * ui_page_player.c —— 单曲播放页(UI_SUB_PLAYER, 第五轮: 460×460 方屏通栏重排)
 *
 * 双模式布局(460×460 方屏, 去掉一切按圆逐行变窄的宽度计算):
 *   - 顶部: 歌名 (16, 26, 428×27) + 歌手 (16, 56, 428×27) + 胶囊/圆点双模式指示 (y=95, 位置不变)
 *   - 中央可点热区 s_stage (0, 104, 460×254): 轻点在「滚动歌词」与「播放动画」间切换
 *       · 模式 A(滚动歌词): 7 行定槽(cur-3 .. cur+3), 全部同宽 436 (x=12..448),
 *         当前句带品牌红微光高亮条(12, 200, 436×60, r=14) + 纯白 2 行换行居中;
 *         覆盖 IDLE / LOADING / READY / UNSYNCED / NONE。
 *       · 模式 B(播放动画): 动画区 (12, 126, 436×212), 436px 通栏细轴线 + 13 根律动音柱
 *         (总宽 428px, x=16..444, 高 20~196px, 品牌红→银灰对称渐变, 12fps, 0 PSRAM)。
 *   - 底部: 复用 ui_bar 三枚播放按键(与列表页坐标 100% 重合, 位置不变)
 *
 * 节能硬纪律(交接说明 §5.2): 仅当同时满足「在前台单曲页 && 动画模式 && 正在播放 && UI_ANIM_FPS > 0」时
 * 动画定时器才运行; 切离页面 / 切歌词 / 暂停 / 空闲 / 熄屏时 0 次定时刷屏。
 */
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_anim_math.h"
#include "ui_bar.h"
#include "ui_lyric_sync.h"
#include "ui_model.h"
#include "ui_pages_internal.h"

#define TITLE_Y         26
#define ARTIST_Y        56
#define LINE_H          27

#define DOT_Y           95
#define DOT_H           5
#define DOT_ON_W        18
#define DOT_OFF_W       6
#define DOT_GAP         6

#define STAGE_Y         104
#define STAGE_H         254

/* 动画容器(方屏通栏宽 436, x=12..448, y=126..338, 中心 y=232) */
#define ANIM_Y0         126
#define ANIM_H          212
#define ANIM_CENTER_Y   (ANIM_H / 2)

/* 13 根律动音柱对称配色(品牌红渐变 + 银灰, 全屏仅品牌红一色系 + 灰度) */
static const uint32_t BAR_COLOR_PLAY[UI_ANIM_BAR_COUNT] = {
    0x4E4E56, 0x767680, 0xA8A8B2, 0xE5E5EA,
    0xF27E7E, 0xF05858, UI_MC_PRIMARY, 0xF05858, 0xF27E7E,
    0xE5E5EA, 0xA8A8B2, 0x767680, 0x4E4E56,
};
static const uint32_t BAR_COLOR_IDLE[UI_ANIM_BAR_COUNT] = {
    0x323238, 0x3A3A42, 0x42424A, 0x4C4C54,
    0x565660, 0x62626C, 0x72727E, 0x62626C, 0x565660,
    0x4C4C54, 0x42424A, 0x3A3A42, 0x323238,
};

/* 7 行歌词定槽的纵向位置与灰度(方屏全部同宽 UI_CONTENT_W = 436, x = 12) */
typedef struct {
    int      scr_y;
    int      h;
    uint32_t color;
    bool     is_cur;
} lrc_slot_spec_t;

static const lrc_slot_spec_t LRC_SPEC[UI_LYRIC_SLOTS] = {
    { 108, 27, UI_MC_LYR_ADJ3, false }, /* cur-3: x=12, w=436 */
    { 138, 27, UI_MC_LYR_ADJ2, false }, /* cur-2: x=12, w=436 */
    { 168, 27, UI_MC_LYR_ADJ1, false }, /* cur-1: x=12, w=436 */
    { 200, 60, UI_MC_WHITE,    true  }, /* cur  : x=12, w=436 (2 行居中 + 品牌红微光高亮条) */
    { 265, 27, UI_MC_LYR_ADJ1, false }, /* cur+1: x=12, w=436 */
    { 295, 27, UI_MC_LYR_ADJ2, false }, /* cur+2: x=12, w=436 */
    { 325, 27, UI_MC_LYR_ADJ3, false }, /* cur+3: x=12, w=436 */
};

static lv_obj_t   *s_title;
static lv_obj_t   *s_artist;
static lv_obj_t   *s_dot[2];
static lv_obj_t   *s_stage;
static lv_obj_t   *s_lrc_box;
static lv_obj_t   *s_lrc_cur_pill;
static lv_obj_t   *s_lrc[UI_LYRIC_SLOTS];
static lv_obj_t   *s_anim_box;
static lv_obj_t   *s_bars[UI_ANIM_BAR_COUNT];
static ui_bar_t    s_bar;
static lv_timer_t *s_anim_timer;

/* 状态与变更检测缓存 */
static bool             s_active;             /* 当前是否在前台显示单曲页 */
static bool             s_prefer_lyric = true;/* 用户偏好: 默认优先滚动歌词(不因某首无歌词被覆盖) */
static bool             s_anim_mode;          /* 当前实际呈现的模式: false=歌词, true=动画 */
static bool             s_mode_inited;
static bool             s_timer_running;
static bool             c_cur_pill_on;

static char             c_title[100];
static char             c_artist[100];
static char             c_lrc_text[UI_LYRIC_SLOTS][132];
static uint32_t         c_cur_lrc_color = 0xFFFFFFFFu;

static uint32_t         s_lrc_times[UI_LYRIC_MAX_LINES];
static uint16_t         s_lrc_time_cnt;
static uint32_t         c_lrc_ver = 0xFFFFFFFFu;
static uint64_t         c_lrc_song_id = UINT64_MAX;
static int              c_cur_line = -99;
static ui_lyric_state_t c_rendered_state = (ui_lyric_state_t)-1;

static uint32_t         s_anim_frame;
static uint16_t         c_bar_h[UI_ANIM_BAR_COUNT];
static int              c_anim_playing = -1;  /* -1=未初始化, 0=静止, 1=播放 */

/* ==================== 动画渲染与定时器节能控制 ==================== */

static void apply_bars_heights(const uint16_t h[UI_ANIM_BAR_COUNT])
{
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        if (h[i] == c_bar_h[i]) continue;
        c_bar_h[i] = h[i];
        lv_obj_set_height(s_bars[i], h[i]);
        lv_obj_set_y(s_bars[i], ANIM_CENTER_Y - (int)h[i] / 2);
    }
}

static void apply_bars_colors(bool playing)
{
    int want = playing ? 1 : 0;
    if (want == c_anim_playing) return;
    c_anim_playing = want;
    const uint32_t *pal = playing ? BAR_COLOR_PLAY : BAR_COLOR_IDLE;
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        lv_obj_set_style_bg_color(s_bars[i], lv_color_hex(pal[i]), 0);
    }
}

static void pause_anim_timer(void)
{
    if (s_anim_timer != NULL && s_timer_running) {
        lv_timer_pause(s_anim_timer);
        s_timer_running = false;
    }
}

static void sync_anim_state(bool playing)
{
    /* 节能硬纪律: 不在前台 / 不在动画模式 / 未在播放 → 停定时器 */
    bool should_run = (s_active && s_anim_mode && playing && UI_ANIM_FPS > 0);
    if (s_anim_timer != NULL) {
        if (should_run && !s_timer_running) {
            lv_timer_resume(s_anim_timer);
            s_timer_running = true;
        } else if (!should_run && s_timer_running) {
            lv_timer_pause(s_anim_timer);
            s_timer_running = false;
        }
    }

    if (!s_anim_mode) return;
    apply_bars_colors(playing);
    if (!playing) {
        uint16_t rest[UI_ANIM_BAR_COUNT];
        ui_anim_bars_compute(0, false, 0, rest);
        apply_bars_heights(rest);
    } else if (UI_ANIM_FPS == 0) {
        /* 退路 0fps 静态模式: 仅切态时画一帧美观静态音柱 */
        uint16_t st[UI_ANIM_BAR_COUNT];
        for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) st[i] = ui_anim_bars_static_h(i);
        apply_bars_heights(st);
    }
}

static void anim_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    const ui_model_t *m = ui_model();
    if (!s_active || !s_anim_mode || m->player.state != UI_PLAYER_PLAYING) {
        pause_anim_timer();
        return;
    }
    uint16_t h[UI_ANIM_BAR_COUNT];
    ui_anim_bars_compute(s_anim_frame++, true, 0, h);
    apply_bars_colors(true);
    apply_bars_heights(h);
}

/* ==================== 歌词状态归一化与模式切换 ==================== */

static void set_cur_pill_visible(bool on)
{
    if (on == c_cur_pill_on) return;
    c_cur_pill_on = on;
    lv_obj_set_style_bg_opa(s_lrc_cur_pill, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(s_lrc_cur_pill, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
}

static void update_mode_dots(bool anim_mode)
{
    int total_w = DOT_ON_W + DOT_GAP + DOT_OFF_W;
    int x0 = UI_SCREEN_CX - total_w / 2;
    int w0 = anim_mode ? DOT_OFF_W : DOT_ON_W;
    int w1 = anim_mode ? DOT_ON_W : DOT_OFF_W;

    lv_obj_set_pos(s_dot[0], x0, DOT_Y);
    lv_obj_set_size(s_dot[0], w0, DOT_H);
    lv_obj_set_style_bg_color(s_dot[0], lv_color_hex(anim_mode ? UI_MC_DOT_OFF : UI_MC_PRIMARY), 0);

    lv_obj_set_pos(s_dot[1], x0 + w0 + DOT_GAP, DOT_Y);
    lv_obj_set_size(s_dot[1], w1, DOT_H);
    lv_obj_set_style_bg_color(s_dot[1], lv_color_hex(anim_mode ? UI_MC_PRIMARY : UI_MC_DOT_OFF), 0);
}

static ui_lyric_state_t effective_lyric_state(const ui_model_t *m)
{
    if (m->player.state == UI_PLAYER_IDLE && m->player.song_id == 0) {
        return UI_LYRIC_IDLE;
    }
    if (m->lyric.state == UI_LYRIC_NONE) {
        return UI_LYRIC_NONE;
    }
    /* 歌已切但歌词还没跟上: 视为加载中, 防止串显上一首的歌词 */
    if (m->player.song_id != 0 && m->lyric.song_id != m->player.song_id) {
        return UI_LYRIC_LOADING;
    }
    if ((m->lyric.state == UI_LYRIC_READY || m->lyric.state == UI_LYRIC_UNSYNCED) &&
        m->lyric.line_count == 0) {
        return UI_LYRIC_NONE;
    }
    return m->lyric.state;
}

static void apply_mode(bool anim_mode, bool playing)
{
    if (s_mode_inited && anim_mode == s_anim_mode) {
        sync_anim_state(playing);
        return;
    }
    s_mode_inited = true;
    s_anim_mode = anim_mode;

    lv_obj_set_hidden(s_lrc_box, anim_mode);
    lv_obj_set_hidden(s_anim_box, !anim_mode);
    update_mode_dots(anim_mode);

    if (anim_mode) {
        /* 刚切入动画模式立即画一帧, 避免等一个定时器周期 */
        apply_bars_colors(playing);
        uint16_t h[UI_ANIM_BAR_COUNT];
        if (playing && UI_ANIM_FPS == 0) {
            for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) h[i] = ui_anim_bars_static_h(i);
        } else {
            ui_anim_bars_compute(s_anim_frame, playing, 0, h);
        }
        apply_bars_heights(h);
    }
    sync_anim_state(playing);
}

static void set_single_center_lyric(const char *msg, uint32_t color)
{
    set_cur_pill_visible(false);
    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        const char *txt = (k == UI_LYRIC_CUR_SLOT) ? msg : "";
        ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), txt);
    }
    ui_util_set_text_color_if_changed(s_lrc[UI_LYRIC_CUR_SLOT], &c_cur_lrc_color, color);
}

static void refresh_lyrics(const ui_model_t *m, ui_lyric_state_t eff)
{
    if (eff == UI_LYRIC_LOADING) {
        c_rendered_state = UI_LYRIC_LOADING;
        c_cur_line = -99;
        set_single_center_lyric("正在加载歌词…", UI_MC_TEXT2);
        return;
    }
    if (eff == UI_LYRIC_NONE || eff == UI_LYRIC_IDLE) {
        c_rendered_state = eff;
        c_cur_line = -99;
        set_single_center_lyric("暂无歌词", UI_MC_TEXT2);
        return;
    }

    /* 仅当歌词 version 或 song_id 变化时拷一次时间戳, 避免每 200ms 跨模块加锁 */
    if (m->lyric.version != c_lrc_ver || m->lyric.song_id != c_lrc_song_id) {
        c_lrc_ver = m->lyric.version;
        c_lrc_song_id = m->lyric.song_id;
        c_cur_line = -99;
        if (eff == UI_LYRIC_READY) {
            s_lrc_time_cnt = ui_ctl_lyric_copy_times(m->lyric.song_id,
                                                     s_lrc_times, UI_LYRIC_MAX_LINES);
        } else {
            s_lrc_time_cnt = 0;
        }
    }

    if (eff == UI_LYRIC_READY && s_lrc_time_cnt > 0) {
        int cur = ui_lyric_find_line(s_lrc_times, (int)s_lrc_time_cnt,
                                     m->player.pos_ms, UI_LYRIC_LEAD_MS);
        if (cur == c_cur_line && c_rendered_state == UI_LYRIC_READY) return;
        c_cur_line = cur;
        c_rendered_state = UI_LYRIC_READY;
        set_cur_pill_visible(cur >= 0);

        int slots[UI_LYRIC_SLOTS];
        ui_lyric_window_slots(cur, (int)s_lrc_time_cnt, slots);
        for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
            if (k == UI_LYRIC_CUR_SLOT && cur < 0) {
                /* 前奏期: 中央显示轻柔 "···", 首句在下方槽 4 预告 */
                ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), "···");
                ui_util_set_text_color_if_changed(s_lrc[k], &c_cur_lrc_color, UI_MC_TEXT2);
            } else if (slots[k] >= 0) {
                ui_lyric_line_t line;
                const char *txt = ui_ctl_lyric_line(m->lyric.song_id, (uint16_t)slots[k], &line)
                                  ? line.text : "";
                ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), txt);
                if (k == UI_LYRIC_CUR_SLOT) {
                    ui_util_set_text_color_if_changed(s_lrc[k], &c_cur_lrc_color, UI_MC_WHITE);
                }
            } else {
                ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), "");
            }
        }
        return;
    }

    /* 无时间戳歌词(UI_LYRIC_UNSYNCED, 或 READY 但未拷到时间戳的兜底): 显示前 7 行 */
    if (c_rendered_state == UI_LYRIC_UNSYNCED && c_cur_line == 0) return;
    c_rendered_state = UI_LYRIC_UNSYNCED;
    c_cur_line = 0;
    set_cur_pill_visible(false);

    int slots[UI_LYRIC_SLOTS];
    ui_lyric_unsynced_slots(0, (int)m->lyric.line_count, slots);
    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        if (slots[k] >= 0) {
            ui_lyric_line_t line;
            const char *txt = ui_ctl_lyric_line(m->lyric.song_id, (uint16_t)slots[k], &line)
                              ? line.text : "";
            ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), txt);
        } else {
            ui_util_set_text_if_changed(s_lrc[k], c_lrc_text[k], sizeof(c_lrc_text[k]), "");
        }
    }
    ui_util_set_text_color_if_changed(s_lrc[UI_LYRIC_CUR_SLOT], &c_cur_lrc_color, UI_MC_TEXT);
}

static void refresh(void);

static void stage_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    if (ui_nav_suppress_click()) return;

    const ui_model_t *m = ui_model();
    ui_lyric_state_t eff = effective_lyric_state(m);
    if (s_anim_mode) {
        /* 尝试切回歌词模式 */
        if ((eff == UI_LYRIC_NONE || eff == UI_LYRIC_IDLE) && UI_CFG_LYRIC_NONE_ANIM) {
            s_prefer_lyric = true;      /* 保留偏好, 下首有歌词时自动回歌词模式 */
            ui_hint_text("暂无歌词");
            return;
        }
        s_prefer_lyric = true;
    } else {
        s_prefer_lyric = false;
    }
    refresh();
}

/* ==================== 页面生命周期 ==================== */

static void create(lv_obj_t *root, int w, int h)
{
    (void)w; (void)h;

    /* ---- 顶部歌名 / 歌手通栏(x=16, 宽 428) + 双模式指示点(y=95 位置不变) ---- */
    s_title = ui_util_label(root, UI_MC_TEXT, "");
    lv_obj_set_pos(s_title, UI_TEXT_MARGIN, TITLE_Y);
    lv_obj_set_size(s_title, UI_TEXT_FULL_W, LINE_H);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);

    s_artist = ui_util_label(root, UI_MC_TEXT2, "");
    lv_obj_set_pos(s_artist, UI_TEXT_MARGIN, ARTIST_Y);
    lv_obj_set_size(s_artist, UI_TEXT_FULL_W, LINE_H);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_artist, LV_TEXT_ALIGN_CENTER, 0);

    for (int i = 0; i < 2; i++) {
        lv_obj_t *d = lv_obj_create(root);
        ui_util_set_inert(d);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, lv_color_hex(UI_MC_DOT_OFF), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(d, 0, 0);
        lv_obj_set_style_shadow_width(d, 0, 0);
        lv_obj_set_style_pad_all(d, 0, 0);
        s_dot[i] = d;
    }
    update_mode_dots(false);

    /* ---- 中央切换热区(横向铺满 460, 透明无按压底色闪烁) ---- */
    s_stage = lv_button_create(root);
    lv_obj_set_pos(s_stage, 0, STAGE_Y);
    lv_obj_set_size(s_stage, UI_SCREEN_W, STAGE_H);
    ui_util_plain_obj(s_stage);
    lv_obj_set_style_bg_opa(s_stage, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_scrollbar_mode(s_stage, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_stage, stage_clicked, LV_EVENT_CLICKED, NULL);

    /* ---- 模式 A: 7 行等宽通栏滚动歌词(全部 x=12, 宽 436) ---- */
    s_lrc_box = lv_obj_create(s_stage);
    ui_util_set_inert(s_lrc_box);
    ui_util_plain_obj(s_lrc_box);
    lv_obj_set_pos(s_lrc_box, 0, 0);
    lv_obj_set_size(s_lrc_box, UI_SCREEN_W, STAGE_H);
    lv_obj_set_scrollbar_mode(s_lrc_box, LV_SCROLLBAR_MODE_OFF);

    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        const lrc_slot_spec_t *sp = &LRC_SPEC[k];
        int32_t rel_y = sp->scr_y - STAGE_Y;

        if (sp->is_cur) {
            /* 当前句容器: x=12, 宽 436, 品牌红微光高亮条 + 2 行换行垂直居中 */
            lv_obj_t *box = lv_obj_create(s_lrc_box);
            ui_util_set_inert(box);
            lv_obj_set_pos(box, UI_CONTENT_X, rel_y);
            lv_obj_set_size(box, UI_CONTENT_W, sp->h);
            lv_obj_set_style_radius(box, 14, 0);
            lv_obj_set_style_bg_color(box, lv_color_hex(UI_MC_LYR_CUR_BG), 0);
            lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(box, lv_color_hex(UI_MC_LYR_CUR_BDR), 0);
            lv_obj_set_style_border_width(box, 1, 0);
            lv_obj_set_style_border_opa(box, LV_OPA_TRANSP, 0);
            lv_obj_set_style_shadow_width(box, 0, 0);
            lv_obj_set_style_pad_all(box, 0, 0);
            lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
            s_lrc_cur_pill = box;

            lv_obj_t *lb = ui_util_label(box, sp->color, "");
            lv_obj_set_width(lb, UI_CONTENT_W - 24);
            lv_obj_set_style_max_height(lb, sp->h - 4, 0);
            lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(lb, LV_ALIGN_CENTER, 0, 0);
            s_lrc[k] = lb;
        } else {
            lv_obj_t *lb = ui_util_label(s_lrc_box, sp->color, "");
            lv_obj_set_pos(lb, UI_CONTENT_X, rel_y);
            lv_obj_set_size(lb, UI_CONTENT_W, sp->h);
            lv_obj_set_style_pad_hor(lb, 4, 0);     /* 文本落在 x=16..444, 容器同宽 436 */
            lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
            s_lrc[k] = lb;
        }
    }

    /* ---- 模式 B: 13 根方屏通栏律动音柱(容器宽 436, 音柱总宽 428, 0 PSRAM) ---- */
    s_anim_box = lv_obj_create(s_stage);
    ui_util_set_inert(s_anim_box);
    ui_util_plain_obj(s_anim_box);
    lv_obj_set_pos(s_anim_box, UI_CONTENT_X, ANIM_Y0 - STAGE_Y);
    lv_obj_set_size(s_anim_box, UI_CONTENT_W, ANIM_H);
    lv_obj_set_scrollbar_mode(s_anim_box, LV_SCROLLBAR_MODE_OFF);

    /* 通栏居中细基线(宽 436, x=12..448): 暂停态也有稳定的声谱视觉锚点 */
    lv_obj_t *axis = lv_obj_create(s_anim_box);
    ui_util_set_inert(axis);
    ui_util_plain_obj(axis);
    lv_obj_set_size(axis, UI_CONTENT_W, 2);
    lv_obj_set_pos(axis, 0, ANIM_CENTER_Y - 1);
    lv_obj_set_style_bg_color(axis, lv_color_hex(UI_MC_LINE), 0);
    lv_obj_set_style_bg_opa(axis, LV_OPA_COVER, 0);

    int start_x = (UI_CONTENT_W - UI_ANIM_TOTAL_W) / 2;     /* 4 -> 屏幕 x=16..444 */
    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        lv_obj_t *b = lv_obj_create(s_anim_box);
        ui_util_set_inert(b);
        lv_obj_set_size(b, UI_ANIM_BAR_W, UI_ANIM_BAR_MIN_H);
        lv_obj_set_pos(b, start_x + i * (UI_ANIM_BAR_W + UI_ANIM_BAR_GAP),
                       ANIM_CENTER_Y - UI_ANIM_BAR_MIN_H / 2);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(BAR_COLOR_IDLE[i]), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_scrollbar_mode(b, LV_SCROLLBAR_MODE_OFF);
        s_bars[i] = b;
        c_bar_h[i] = UI_ANIM_BAR_MIN_H;
    }
    lv_obj_set_hidden(s_anim_box, true);

    /* ---- 底部三按键(与列表页共用 ui_bar, 坐标不变) ---- */
    ui_bar_create(&s_bar, root, 0);

    /* 12fps 动画定时器: 创建后立刻暂停, 仅在动画播放态恢复 */
    if (UI_ANIM_PERIOD_MS > 0) {
        s_anim_timer = lv_timer_create(anim_timer_cb, UI_ANIM_PERIOD_MS, NULL);
        lv_timer_pause(s_anim_timer);
        s_timer_running = false;
    }
}

static void on_enter(void)
{
    s_active = true;
}

static void on_leave(void)
{
    s_active = false;
    pause_anim_timer();
}

static void refresh(void)
{
    const ui_model_t *m = ui_model();

    /* ---- 顶部歌名 / 歌手 ---- */
    const char *title = m->player.title[0] != 0
                        ? m->player.title
                        : (m->player.state == UI_PLAYER_IDLE ? "未在播放" : "正在加载…");
    ui_util_set_text_if_changed(s_title, c_title, sizeof(c_title), title);
    ui_util_set_text_if_changed(s_artist, c_artist, sizeof(c_artist), m->player.artist);

    /* ---- 决定实际展示模式(歌词 vs 动画) ---- */
    ui_lyric_state_t eff = effective_lyric_state(m);
    bool playing = (m->player.state == UI_PLAYER_PLAYING);
    bool want_anim;
    if (!s_prefer_lyric) {
        want_anim = true;
    } else if (eff == UI_LYRIC_NONE || eff == UI_LYRIC_IDLE) {
        want_anim = (UI_CFG_LYRIC_NONE_ANIM != 0);
    } else {
        want_anim = false;
    }

    apply_mode(want_anim, playing);
    if (!s_anim_mode) {
        refresh_lyrics(m, eff);
    }

    /* ---- 底部三按键 ---- */
    ui_bar_refresh(&s_bar, m->player.state);
}

const ui_sub_ops_t ui_sub_player = {
    .create = create,
    .refresh = refresh,
    .on_enter = on_enter,
    .on_leave = on_leave,
};
