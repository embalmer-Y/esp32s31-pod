/*
 * ui_model.h —— UI 数据模型契约(L4 页面 ↔ 设备后端 L5)
 *
 * 约定(沿袭 esp-cube 的做法, DESIGN.md §7.4 "UI 只依赖一份数据模型"):
 *   - ui_model() 返回只读快照; 【单写者】是设备后端(main/ui_port_*.c): 订阅事件总线
 *     更新它。页面不直接订阅任何东西, 在 LVGL 定时器里轮询快照。
 *   - 页面代码只 include 本头(不 include 任何 L1-L3 固件头), 平台无关。
 *   - int/bool/枚举字段按原子读写使用; 【字符串与位图指针】的写入必须与 LVGL 任务互斥
 *     (设备侧 lvgl_port_lock), 页面只在 LVGL 任务里读。
 *   - ui_ctl_* 是页面 → 设备的控制请求, 由设备后端实现。
 *
 * 模型按功能分组(系统 / 网络 / 配网 / 登录 / 歌单 / 播放 / 歌词 / 提示), 见文件后半; 页面只读自己那一组。
 *   (2026-11-30 界面重新设计: 歌单从一份变成"每个歌单源一份", 播放器多带当前歌的信息, 新增歌词一组。设备后端先把新加的部分
 *    接成空实现 —— 每日推荐 / 热门歌曲两个源是 UI_LIB_UNAVAILABLE, 歌词是 UI_LYRIC_NONE, 真数据随后接上。)
 * 枚举的数值要和事件词汇表(pod_events.h)里对应的一致 —— 断言放在能同时看到两边的装配层(main/ui_port_model.c),
 * 本组件不依赖事件词汇表。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_BATT_DISCHARGING = 0,
    UI_BATT_CHARGING = 1,
    UI_BATT_FULL = 2,
    UI_BATT_NOT_CHARGING = 3,   /* 接着电但没在充(充满了/条件不满足) */
} ui_batt_state_t;

typedef enum {
    UI_NET_OFF = 0,             /* 没有凭据或 WiFi 未启动 */
    UI_NET_CONNECTING = 1,
    UI_NET_UP = 2,
} ui_net_state_t;

/* 当前显示哪一页(由设备后端按启动流程决定, DESIGN.md §2) */
typedef enum {
    UI_PAGE_TOUCH_TEST = 0,     /* M0 的触摸测试页(调试用, 平时不显示) */
    UI_PAGE_PROV,               /* 配网页(DESIGN.md §3.2 ①) */
    UI_PAGE_NET,                /* 联网中 / 没网时的状态页(有网之后进登录页) */
    UI_PAGE_LOGIN,              /* 登录页(DESIGN.md §3.2 ②): 二维码 / 状态 / 登录成功 */
    UI_PAGE_HOME,               /* 主页(DESIGN.md §3.2 ③): "我喜欢的音乐"列表 + 迷你播放条(M3) */
} ui_page_t;

/* 歌单载入状态(DESIGN.md §5.3) —— 数值与事件总线上的 cube_lib_state_t 一致 */
typedef enum {
    UI_LIB_NONE = 0,            /* 没有歌单(没登录) */
    UI_LIB_LOADING,             /* 正在载入(lib_count 是已到的首数, 这些歌已经可以显示 / 播放) */
    UI_LIB_READY,               /* 载入完成 */
    UI_LIB_EMPTY,               /* 一首歌都没有 */
    UI_LIB_ERROR,               /* 载入失败(稍后自动重试) */
    UI_LIB_UNAVAILABLE,         /* 这个歌单源的数据没有接上(现在三个源都接上了, 留着备用): 不会自己好, 界面显示"暂不可用" */
} ui_lib_state_t;

/* 歌单源: 主页的几个入口。数值只在界面契约里有意义(事件词汇表里没有对应的枚举) */
typedef enum {
    UI_SRC_DAILY = 0,           /* 每日推荐 */
    UI_SRC_HOT   = 1,           /* "热门歌曲(平台的榜单)"(指平台的榜单还是最近播放过的歌, 用户还没有定) */
    UI_SRC_LIKED = 2,           /* 我喜欢的音乐 */
    UI_SRC_COUNT = 3,
} ui_source_t;

/* 播放器状态(DESIGN.md §5.4) —— 数值与事件总线上的 cube_player_state_t 一致 */
typedef enum {
    UI_PLAYER_IDLE = 0,         /* 没在播 */
    UI_PLAYER_LOADING,          /* 正在取地址 / 连接 / 攒缓冲 */
    UI_PLAYER_PLAYING,
    UI_PLAYER_PAUSED,
} ui_player_state_t;

/* 给用户的提示(DESIGN.md §3.3 的 toast) —— 数值与事件总线上的 cube_player_toast_t 一致 */
typedef enum {
    UI_TOAST_NONE = 0,
    UI_TOAST_SKIP,              /* 该歌曲暂时无法播放, 已跳过 */
    UI_TOAST_NET,               /* 网络出错 */
    UI_TOAST_ALL_SKIP,          /* 连着太多首都播不了, 停下来了 */
    UI_TOAST_TRIAL,             /* 这首歌只能试听片段 */
} ui_toast_t;

/* 歌单里的一首: 页面按序号向设备后端要(ui_ctl_lib_row), 歌单可能上千首, 不整体放进模型 */
typedef struct {
    bool     valid;             /* 这个序号上有歌 */
    bool     unplayable;        /* 播不了(没版权 / 账号没权限 / 试过取不到地址): 整行置灰 */
    char     name[96];          /* 歌名(UTF-8) */
    char     artist[96];        /* 第一位歌手 */
    uint32_t duration_ms;       /* 时长; 0 = 不知道 */
} ui_lib_row_t;

/* 配网窗口状态 —— 数值与事件总线上的 cube_prov_state_t 一致 */
typedef enum {
    UI_PROV_STOPPED = 0,
    UI_PROV_WAIT_PHONE,
    UI_PROV_PHONE_CONNECTED,
    UI_PROV_CONNECTING,
    UI_PROV_FAILED,
    UI_PROV_SUCCESS,
} ui_prov_state_t;

/* 登录状态(DESIGN.md §5.2) —— 数值与事件总线上的 cube_login_state_t 一致 */
typedef enum {
    UI_LOGIN_OFFLINE = 0,       /* 没网 */
    UI_LOGIN_CHECKING,          /* 正在确认保存的登录态 */
    UI_LOGIN_LOGGED_IN,         /* 已登录 */
    UI_LOGIN_GETTING_QR,        /* 正在取二维码 */
    UI_LOGIN_WAIT_SCAN,         /* 等用户扫码 */
    UI_LOGIN_SCANNED,           /* 已扫码, 等用户在手机上确认 */
    UI_LOGIN_EXPIRED,           /* 二维码过期 */
    UI_LOGIN_CONFIRMING,        /* 授权成功, 正在确认 / 落盘 */
    UI_LOGIN_ERROR,             /* 出错(自动重试中, 或等用户点刷新) */
    UI_LOGIN_BLOCKED,           /* 被网易云风控拒绝(要求人机验证 / 换登录方式), 设备无法完成; 等用户点刷新 */
    UI_LOGIN_COOKIE_BAD,        /* 扫码成功但拿到的 cookie 不算登录(刷新也不行); 等用户点刷新 */
} ui_login_state_t;

/* ==================== 模型按功能分成的几组 ====================
 * 每组对应一个数据来源(或一类使用者); 页面只读自己关心的那一组。组的内部布局可以调整, 页面不要一次抄走整个模型。 */

/* 设备与设置 */
typedef struct {
    int      volume;            /* 0-100 */
    int      brightness;        /* 0-100。现在没有页面读它(控制台 `bl` 报"当前"时读); 留给 M4 的设置菜单(DESIGN.md §3.2 的 ⚙ 菜单里有亮度) */
    uint8_t  battery_pct;       /* 0~100; 0xFF = 电量计读数无效 */
    uint8_t  battery_state;     /* ui_batt_state_t。现在没有页面读它(页面只显示百分比); 电量显示归 M4, 届时定要不要区分在不在充电 */
    bool     sd_ok;             /* TF 卡已挂载 */
    bool     time_synced;       /* 系统时间可信(SNTP/RTC/手动) */
    uint8_t  month;             /* 月份 1~12; 0 = 还不知道(时间没同步)。主页"每日推荐"卡片显示日期用(2026-11-30 界面第三轮) */
    uint8_t  day;               /* 日 1~31; 0 = 还不知道 */
} ui_sys_t;

/* WiFi 链路(联网状态页) */
typedef struct {
    ui_net_state_t state;
    char     ssid[33];          /* 已连上/正在连的热点名 */
    int8_t   rssi;              /* 信号 dBm; 127 = 未知 */
    char     ip[16];            /* 点分十进制; 空串 = 没有 */
} ui_net_t;

/* 配网窗口(配网页) */
typedef struct {
    ui_prov_state_t state;
    char     ssid[33];          /* 热点名 */
    char     pass[12];          /* 热点密码(显示在屏上的一次性密码) */
    char     msg[72];           /* 给人看的状态/失败原因(屏幕用短文案) */
    /* 配网页地址的二维码: 模块位图, 1 位/模块, 行优先, 每行从所在字节最高位起;
     * 模块 (x, y) → 第 (y*size+x)/8 字节的第 7-(y*size+x)%8 位, 1 = 黑。
     * NULL = 没有二维码可画。缓冲由设备后端提供并保持有效 */
    const uint8_t *qr;
    uint8_t  qr_size;           /* 边长(模块数): 21, 25, 29 … */
} ui_prov_t;

/* 登录态(登录页; 主页的歌单头只读昵称) */
typedef struct {
    ui_login_state_t state;
    bool     can_refresh;       /* "刷新二维码"按钮该出现(过期 / 出错且不再自动重试) */
    char     msg[48];           /* 状态文案(屏幕用短文案) */
    char     nick[64];          /* 登录成功后的昵称; 否则是空串 */
    uint64_t uid;               /* 现在没有页面读它(控制台的 `login` 命令直接问登录态组件, 不经模型); 留给 M4 的"关于"菜单, 未定 */
    /* 登录二维码(网易云登录地址): 位图格式同 ui_prov_t.qr。只在"等扫码 / 已扫码"两个状态下
     * 非 NULL —— 设备后端负责按状态置空, 页面据此显示或隐藏 */
    const uint8_t *qr;
    uint8_t  qr_size;
} ui_login_t;

/* 歌单(主页) */
typedef struct {
    ui_lib_state_t state;
    uint32_t count;             /* 已经可以显示 / 播放的首数(载入中逐批增加) */
    uint32_t total;             /* 歌单里的歌曲数 */
    char     name[96];          /* 歌单名 */
} ui_lib_t;

/* 播放器: 列表页底部的控制栏、单曲播放页、列表里"正在播放"的那一行 */
typedef struct {
    ui_player_state_t state;
    int32_t  index;             /* 当前这首在 source 里的序号; -1 = 没在播 */
    uint32_t pos_ms;            /* 播放进度; 没在播 = 0(每次节拍更新) */
    uint32_t duration_ms;       /* 当前这首的总时长; 0 = 不知道 */
    /* 下面三项是"当前是哪一首", 设备后端在持锁时一起更新(页面拿 song_id 判断换歌了没有) */
    ui_source_t source;         /* 当前这首属于哪个歌单源 */
    uint64_t song_id;           /* 当前这首的歌 id; 0 = 没在播 */
    char     title[96];         /* 当前这首的歌名(UTF-8) */
    char     artist[96];        /* 当前这位歌手(UTF-8) */
} ui_player_t;

/* 歌词(单曲播放页) */
typedef enum {
    UI_LYRIC_IDLE = 0,          /* 没在播 */
    UI_LYRIC_LOADING,           /* 正在取这一首的歌词 */
    UI_LYRIC_READY,             /* 有带时间戳的歌词: 可以跟着进度滚动 */
    UI_LYRIC_UNSYNCED,          /* 有歌词但没有时间戳: 只能整段显示 */
    UI_LYRIC_NONE,              /* 没有歌词(纯音乐)、或者没取到 */
} ui_lyric_state_t;

typedef struct {
    ui_lyric_state_t state;
    uint64_t song_id;           /* 这份歌词属于哪一首; 与 player.song_id 不一样就是还没跟上 */
    uint16_t line_count;        /* 歌词行数 */
    uint32_t version;           /* 换了一份歌词就 +1: 页面看到变了才重新取行 */
} ui_lyric_t;

/* 一行歌词: 页面经 ui_ctl_lyric_line 按行号要(歌词可能上百行, 不整体放进模型) */
typedef struct {
    uint32_t time_ms;           /* 这一行开始的时间 */
    char     text[128];         /* 歌词正文(UTF-8, 已去掉时间戳) */
} ui_lyric_line_t;

/* 限时提示(全机共用的那一个胶囊, 页面管理器管): 后面两个是"来了新的"的序号, 页面看到序号变了才动 */
typedef struct {
    ui_toast_t toast;           /* 待显示的播放器提示(NONE = 没有或已过期) */
    uint32_t toast_seq;         /* 每来一条新提示 +1(同一种提示连着来两次也要重新计时) */
    uint32_t volume_seq;        /* 每调一次音量 +1(值可能没变, 比如已经在最大; 熄屏时不加): 页面显示 2 秒音量提示 */
} ui_hint_t;

typedef struct {
    ui_page_t   page;           /* 当前显示哪一页(由设备后端按启动流程决定, DESIGN.md §2); 页面管理器读 */
    ui_sys_t    sys;
    ui_net_t    net;
    ui_prov_t   prov;
    ui_login_t  login;
    ui_lib_t    libs[UI_SRC_COUNT];   /* 每个歌单源一份(下标是 ui_source_t) */
    ui_player_t player;
    ui_lyric_t  lyric;
    ui_hint_t   hint;
} ui_model_t;

/* 只读快照 */
const ui_model_t *ui_model(void);

/* 控制请求(设备后端实现) */
void ui_ctl_set_volume(int percent);
void ui_ctl_volume_step(int delta);      /* 按键调音量: 一次 +5 / −5(到 0 或 100 停住) */
void ui_ctl_set_brightness(int percent);
void ui_ctl_login_refresh(void);       /* 用户点了"刷新二维码" */

/* ---- 歌单与播放 ---- */
/* 用户点进了主页上的某个歌单源: 请设备把它的歌单备好(已经就绪的不用再做什么) */
void ui_ctl_load_source(ui_source_t src);
/* 按歌单源和序号取一首歌(在 LVGL 任务里被调)。返回 false = 这个源 / 这个序号上暂时没有歌 */
bool ui_ctl_lib_row_ex(ui_source_t src, int index, ui_lib_row_t *out);
/* 播放某个歌单源的第 index 首(之后上一首 / 下一首都在这个源里走) */
void ui_ctl_play_ex(ui_source_t src, int index);
void ui_ctl_prev(void);                /* 上一首 */
void ui_ctl_toggle(void);              /* 播放中 → 暂停; 暂停中 → 续播 */
void ui_ctl_next(void);                /* 下一首 */
/* 同上两个的老名字, 只对"我喜欢的音乐"有效(第一版界面在用) */
bool ui_ctl_lib_row(int index, ui_lib_row_t *out);
void ui_ctl_play(int index);

/* ---- 歌词(在 LVGL 任务里被调; song_id 要等于 ui_model()->lyric.song_id, 不是就当没有) ---- */
/* 把某一首的歌词时间戳拷出来(每行一个), 返回实际拷到的行数(0 = 没有带时间戳的歌词)。
 * 页面在 lyric.version 变了的时候调一次, 之后按播放进度自己在里面找当前行 */
uint16_t ui_ctl_lyric_copy_times(uint64_t song_id, uint32_t *out, uint16_t cap);
/* 取第 idx 行歌词。返回 false = 没有这一行 */
bool ui_ctl_lyric_line(uint64_t song_id, uint16_t idx, ui_lyric_line_t *out);

#ifdef __cplusplus
}
#endif
