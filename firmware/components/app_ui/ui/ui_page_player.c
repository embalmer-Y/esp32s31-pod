/*
 * ui_page_player.c —— 单曲播放页(UI_SUB_PLAYER, 设计稿 §2.4 / §4 / §5)
 *
 * 双模式极简布局(460×460 圆屏, R_safe = 218; 无进度条 / 无音量条 / 无封面):
 *   - 顶部: 歌名(136, 30, 188×27) + 歌手(100, 57, 260×27) + 2 枚模式指示点(y=88)
 *   - 中央可点热区 s_stage(50, 96, 360×254): 轻点在「滚动歌词」与「播放动画」间切换
 *       · 模式 A(滚动歌词): 5 行定槽(cur-2..cur+2), 当前句纯白支持 2 行自动换行并垂直居中,
 *         完整覆盖 IDLE / LOADING / READY / UNSYNCED / NONE 全部契约状态;
 *       · 模式 B(播放动画): 候选 A 极简律动音柱(7 根细圆角胶囊竖条, 12fps, 0 PSRAM)
 *   - 底部: 复用 ui_bar 三枚播放按键(与列表页坐标 100% 重合)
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

#define TITLE_X         136
#define TITLE_Y         30
#define TITLE_W         188
#define ARTIST_X        100
#define ARTIST_Y        57
#define ARTIST_W        260
#define LINE_H          27

#define DOT_SZ          6
#define DOT0_X          221
#define DOT1_X          233
#define DOT_Y           88

#define STAGE_X         50
#define STAGE_Y         96
#define STAGE_W         360
#define STAGE_H         254

/* 动画容器(屏幕 120,112 → 相对 s_stage 为 70,16; 220×220) */
#define ANIM_BOX_X      (120 - STAGE_X)
#define ANIM_BOX_Y      (112 - STAGE_Y)
#define ANIM_BOX_SZ     220
#define ANIM_CENTER_Y   (ANIM_BOX_SZ / 2)
#define ANIM_TOTAL_W    (UI_ANIM_BAR_COUNT * UI_ANIM_BAR_W + (UI_ANIM_BAR_COUNT - 1) * UI_ANIM_BAR_GAP)
#define ANIM_START_X    ((ANIM_BOX_SZ - ANIM_TOTAL_W) / 2)

/* 7 根律动音柱对称配色(播放态 vs 静止态) */
static const uint32_t BAR_COLOR_PLAY[UI_ANIM_BAR_COUNT] = {
    0x555555, 0x9A9A9A, 0xE5E5E5, UI_MC_PRIMARY, 0xE5E5E5, 0x9A9A9A, 0x555555,
};
static const uint32_t BAR_COLOR_IDLE[UI_ANIM_BAR_COUNT] = {
    0x3A3A3A, 0x444444, 0x4E4E4E, 0x555555, 0x4E4E4E, 0x444444, 0x3A3A3A,
};

/* 5 行歌词定槽几何(相对 s_stage 坐标)与颜色 */
typedef struct {
    int      x;
    int      y;
    int      w;
    int      h;
    uint32_t color;
    bool     wrap;
} lrc_slot_geom_t;

static const lrc_slot_geom_t LRC_GEOM[UI_LYRIC_SLOTS] = {
    {  84 - STAGE_X, 110 - STAGE_Y, 292, 27, UI_MC_TEXT4,   false },  /* cur-2 */
    {  70 - STAGE_X, 148 - STAGE_Y, 320, 27, UI_MC_LYR_ADJ, false },  /* cur-1 */
    {  66 - STAGE_X, 188 - STAGE_Y, 328, 60, UI_MC_WHITE,   true  },  /* cur(2 行居中) */
    {  70 - STAGE_X, 260 - STAGE_Y, 320, 27, UI_MC_LYR_ADJ, false },  /* cur+1 */
    {  84 - STAGE_X, 298 - STAGE_Y, 292, 27, UI_MC_TEXT4,   false },  /* cur+2 */
};

static lv_obj_t   *s_title;
static lv_obj_t   *s_artist;
static lv_obj_t   *s_dot[2];
static lv_obj_t   *s_stage;
static lv_obj_t   *s_lrc_box;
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

    /* 顶部 2 枚模式指示点: 左=歌词, 右=动画 */
    lv_obj_set_style_bg_color(s_dot[0], lv_color_hex(anim_mode ? UI_MC_DOT_OFF : UI_MC_ICON), 0);
    lv_obj_set_style_bg_color(s_dot[1], lv_color_hex(anim_mode ? UI_MC_ICON : UI_MC_DOT_OFF), 0);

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

        int slots[UI_LYRIC_SLOTS];
        ui_lyric_window_slots(cur, (int)s_lrc_time_cnt, slots);
        for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
            if (k == UI_LYRIC_CUR_SLOT && cur < 0) {
                /* 前奏期: 中央显示轻柔 "···", 首句在下方槽 3 预告 */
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

    /* 无时间戳歌词(UI_LYRIC_UNSYNCED, 或 READY 但未拷到时间戳的兜底): 显示前 5 行 */
    if (c_rendered_state == UI_LYRIC_UNSYNCED && c_cur_line == 0) return;
    c_rendered_state = UI_LYRIC_UNSYNCED;
    c_cur_line = 0;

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

    /* ---- 顶部歌名 / 歌手 / 双模式指示点 ---- */
    s_title = ui_util_label(root, UI_MC_TEXT, "");
    lv_obj_set_pos(s_title, TITLE_X, TITLE_Y);
    lv_obj_set_size(s_title, TITLE_W, LINE_H);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);

    s_artist = ui_util_label(root, UI_MC_TEXT2, "");
    lv_obj_set_pos(s_artist, ARTIST_X, ARTIST_Y);
    lv_obj_set_size(s_artist, ARTIST_W, LINE_H);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_artist, LV_TEXT_ALIGN_CENTER, 0);

    static const int dot_x[2] = { DOT0_X, DOT1_X };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *d = lv_obj_create(root);
        ui_util_set_inert(d);
        lv_obj_set_pos(d, dot_x[i], DOT_Y);
        lv_obj_set_size(d, DOT_SZ, DOT_SZ);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, lv_color_hex(UI_MC_DOT_OFF), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(d, 0, 0);
        lv_obj_set_style_shadow_width(d, 0, 0);
        lv_obj_set_style_pad_all(d, 0, 0);
        s_dot[i] = d;
    }

    /* ---- 中央切换热区(透明, 无按压底色闪烁) ---- */
    s_stage = lv_button_create(root);
    lv_obj_set_pos(s_stage, STAGE_X, STAGE_Y);
    lv_obj_set_size(s_stage, STAGE_W, STAGE_H);
    ui_util_plain_obj(s_stage);
    lv_obj_set_style_bg_opa(s_stage, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_scrollbar_mode(s_stage, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_stage, stage_clicked, LV_EVENT_CLICKED, NULL);

    /* ---- 模式 A: 5 行定槽滚动歌词 ---- */
    s_lrc_box = lv_obj_create(s_stage);
    ui_util_set_inert(s_lrc_box);
    ui_util_plain_obj(s_lrc_box);
    lv_obj_set_pos(s_lrc_box, 0, 0);
    lv_obj_set_size(s_lrc_box, STAGE_W, STAGE_H);
    lv_obj_set_scrollbar_mode(s_lrc_box, LV_SCROLLBAR_MODE_OFF);

    for (int k = 0; k < UI_LYRIC_SLOTS; k++) {
        const lrc_slot_geom_t *g = &LRC_GEOM[k];
        if (g->wrap) {
            /* 当前句容器: 让 1 行或 2 行换行文本始终垂直居中于 60px 槽内 */
            lv_obj_t *box = lv_obj_create(s_lrc_box);
            ui_util_set_inert(box);
            ui_util_plain_obj(box);
            lv_obj_set_pos(box, g->x, g->y);
            lv_obj_set_size(box, g->w, g->h);
            lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);

            lv_obj_t *lb = ui_util_label(box, g->color, "");
            lv_obj_set_width(lb, g->w);
            lv_obj_set_style_max_height(lb, g->h, 0);
            lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(lb, LV_ALIGN_CENTER, 0, 0);
            s_lrc[k] = lb;
        } else {
            lv_obj_t *lb = ui_util_label(s_lrc_box, g->color, "");
            lv_obj_set_pos(lb, g->x, g->y);
            lv_obj_set_size(lb, g->w, g->h);
            lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
            s_lrc[k] = lb;
        }
    }

    /* ---- 模式 B: 候选 A 极简律动音柱(7 根细圆角胶囊竖条, 0 PSRAM) ---- */
    s_anim_box = lv_obj_create(s_stage);
    ui_util_set_inert(s_anim_box);
    ui_util_plain_obj(s_anim_box);
    lv_obj_set_pos(s_anim_box, ANIM_BOX_X, ANIM_BOX_Y);
    lv_obj_set_size(s_anim_box, ANIM_BOX_SZ, ANIM_BOX_SZ);
    lv_obj_set_scrollbar_mode(s_anim_box, LV_SCROLLBAR_MODE_OFF);

    for (int i = 0; i < UI_ANIM_BAR_COUNT; i++) {
        lv_obj_t *b = lv_obj_create(s_anim_box);
        ui_util_set_inert(b);
        lv_obj_set_size(b, UI_ANIM_BAR_W, UI_ANIM_BAR_MIN_H);
        lv_obj_set_pos(b, ANIM_START_X + i * (UI_ANIM_BAR_W + UI_ANIM_BAR_GAP),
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

    /* ---- 底部三按键(与列表页共用 ui_bar, 同坐标) ---- */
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
