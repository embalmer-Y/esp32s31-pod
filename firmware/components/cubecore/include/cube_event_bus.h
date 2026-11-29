/*
 * cube_event_bus.h —— 轻量级进程内事件总线(发布/订阅)
 *
 * 特性(沿袭 esp-cube):
 *   - 订阅回调在【发布者任务上下文】同步执行, 回调必须短小、不得阻塞;
 *   - payload 指针仅在回调执行期间有效, 订阅者如需持有必须自行拷贝;
 *   - 线程安全(spinlock 保护订阅列表与派发过程)。
 *
 * 使用约定(DESIGN.md §4.1): 下层不认识上层, 跨模块通信用事件总线。
 * esp-pod 的事件词汇只保留本产品用得到的; 新事件加在枚举末尾并写明 payload。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 全局事件 ID 定义(模块间唯一通信词汇表, 新事件必须登记在此) ---- */
typedef enum {
    CUBE_EVT_NONE = 0,
    /* 网络(app_net 发) */
    CUBE_EVT_WIFI_CONNECTED,    /* STA 取得 IP, payload: NULL */
    CUBE_EVT_WIFI_DISCONNECTED, /* STA 掉线, payload: int(断开原因码 WIFI_REASON_*, 0 = 未知) */
    /* 时间(app_net 的 SNTP 同步成功 / app_board 手动校时; payload: NULL) */
    CUBE_EVT_TIME_SYNCED,
    /* 音频(app_audio 发) */
    CUBE_EVT_VOLUME_CHANGED,    /* payload: int(0-100) */
    /* 存储(app_storage 发) */
    CUBE_EVT_SD_READY,          /* SD 卡挂载成功, payload: NULL */
    /* 板级服务(app_board 发) */
    CUBE_EVT_KEY,               /* 按键事件, payload: cube_key_evt_t */
    CUBE_EVT_BATTERY,           /* 电池/充电状态变化(仅变化时发), payload: cube_battery_t */
    /* 配网(M1, app_prov_web 发) */
    CUBE_EVT_PROV,              /* 配网窗口状态, payload: cube_prov_evt_t(热点名/密码经 app_prov_web 取) */
    /* 登录态(M2, app_session 发) */
    CUBE_EVT_LOGIN,             /* 网易云登录状态, payload: cube_login_evt_t(二维码经 app_session_qr 取) */
    /* 歌单 / 播放(M3) */
    CUBE_EVT_LIBRARY,           /* "我喜欢的音乐"歌单的载入状态, payload: cube_library_evt_t */
    CUBE_EVT_PLAYER,            /* 播放器状态, payload: cube_player_evt_t */
    /* 后续里程碑在此末尾追加 */
} cube_evt_id_t;

/* 登录状态(CUBE_EVT_LOGIN payload; DESIGN.md §5.2)。数值与 app_session 的 session_state_t
 * 一致(那边有编译期核对) */
typedef enum {
    CUBE_LOGIN_OFFLINE = 0,     /* 没网 */
    CUBE_LOGIN_CHECKING,        /* 正在确认保存的登录态 */
    CUBE_LOGIN_LOGGED_IN,       /* 已登录 */
    CUBE_LOGIN_GETTING_QR,      /* 正在取二维码 */
    CUBE_LOGIN_WAIT_SCAN,       /* 等用户扫码 */
    CUBE_LOGIN_SCANNED,         /* 已扫码, 等用户在手机上确认 */
    CUBE_LOGIN_EXPIRED,         /* 二维码过期 */
    CUBE_LOGIN_CONFIRMING,      /* 授权成功, 正在确认 / 落盘 */
    CUBE_LOGIN_ERROR,           /* 出错(自动重试中, 或等用户点刷新) */
    CUBE_LOGIN_BLOCKED,         /* 被网易云风控拒绝(要求人机验证 / 换登录方式), 设备无法完成; 等用户点刷新(M2, 末尾追加) */
    CUBE_LOGIN_COOKIE_BAD,      /* 扫码成功但拿到的 cookie 不算登录(刷新也不行); 等用户点刷新(M2, 末尾追加) */
} cube_login_state_t;

/* 歌单载入状态(CUBE_EVT_LIBRARY payload; app_ncm 发)。载入在后台任务里做: 找到歌单 → 全部歌曲 id
 * → 分批取歌曲详情, 大歌单要几秒到几十秒。LOADING 期间每取到一批就发一次(count 是已到的首数,
 * 这些歌已经可以显示 / 播放); READY 时 count 是全部 */
typedef enum {
    CUBE_LIB_NONE = 0,          /* 没有歌单(没登录, 或还没开始载入) */
    CUBE_LIB_LOADING,           /* 正在载入 */
    CUBE_LIB_READY,             /* 载入完成, 可以显示了 */
    CUBE_LIB_EMPTY,             /* "喜欢的音乐"里一首歌都没有 */
    CUBE_LIB_ERROR,             /* 载入失败(网络 / 接口 / 登录态) —— 稍后自动重试 */
} cube_lib_state_t;

typedef struct {
    uint8_t  state;             /* cube_lib_state_t */
    uint32_t count;             /* 已经可以用的歌曲数(LOADING 时是进度, READY 时是全部) */
    uint32_t total;             /* 歌单里的歌曲数 */
} cube_library_evt_t;

/* 播放器状态(CUBE_EVT_PLAYER payload; app_player 发) */
typedef enum {
    CUBE_PLAYER_IDLE = 0,       /* 没在播 */
    CUBE_PLAYER_LOADING,        /* 正在取地址 / 连接 / 攒缓冲 */
    CUBE_PLAYER_PLAYING,
    CUBE_PLAYER_PAUSED,
} cube_player_state_t;

/* 给用户的提示(DESIGN.md §3.3 的 toast): 为什么跳了一首 / 为什么停了 */
typedef enum {
    CUBE_PLAYER_TOAST_NONE = 0,
    CUBE_PLAYER_TOAST_SKIP,     /* "该歌曲暂时无法播放, 已跳过" */
    CUBE_PLAYER_TOAST_NET,      /* "网络未连接" */
    CUBE_PLAYER_TOAST_ALL_SKIP, /* 连着跳了太多首都播不了, 停下来了 */
    CUBE_PLAYER_TOAST_TRIAL,    /* "这首歌只能试听片段"(账号没有整首的权限, 服务器只给几十秒) */
} cube_player_toast_t;

typedef struct {
    uint8_t  state;             /* cube_player_state_t */
    uint8_t  toast;             /* cube_player_toast_t(只在这一次状态变化时要提示时非 0) */
    int32_t  index;             /* 当前这首歌在歌单里的序号; -1 = 没有 */
    uint32_t duration_ms;       /* 当前这首歌的时长(来自歌曲详情; 0 = 不知道) */
} cube_player_evt_t;

typedef struct {
    uint8_t  state;             /* cube_login_state_t */
    uint8_t  can_refresh;       /* 1 = "刷新二维码"按钮该出现(过期 / 出错且不再自动重试) */
    char     msg[48];           /* 给人看的文案(屏幕用短文案) */
    char     nickname[64];      /* 登录成功后的昵称; 否则是空串 */
    uint64_t uid;               /* 登录成功后的用户 id; 否则 0 */
} cube_login_evt_t;

/* 配网窗口状态(CUBE_EVT_PROV payload; DESIGN.md §5.1) */
typedef enum {
    CUBE_PROV_STOPPED = 0,      /* 窗口已关 */
    CUBE_PROV_WAIT_PHONE,      /* 热点已开, 等手机来配 */
    CUBE_PROV_PHONE_CONNECTED, /* 有手机连上了热点 */
    CUBE_PROV_CONNECTING,      /* 已收到 WiFi 信息, 正在试连 */
    CUBE_PROV_FAILED,          /* 这次试连失败(msg: 给人看的原因), 回到等手机重试 */
    CUBE_PROV_SUCCESS,         /* 连上了(msg: 热点名), 窗口即将关闭 */
} cube_prov_state_t;

typedef struct {
    uint8_t state;              /* cube_prov_state_t */
    char    msg[64];            /* 给人看的说明(UTF-8); 可以是空串 */
} cube_prov_evt_t;

/* 按键事件(CUBE_EVT_KEY payload)。key: 0=底部按键, 1=电源键(经 AXP2101 中断读出);
 * act: 0=短按(按下后未到长按阈值即松开), 1=长按(按住达到阈值时发一次, 松开不再补发短按)。
 * 产品语义(DESIGN.md §2): 电源键短按 = 音量 +5%; 底部按键短按 = 音量 −5%, 长按 = 亮屏/熄屏;
 * 电源键长按 = 关机(由 PMIC 硬件执行, 固件收到通知时保存设置)。
 * 语义只在 main/keys.c 实现一处, 本层只传递。 */
typedef struct {
    uint8_t key;             /* cube_key_id_t */
    uint8_t act;             /* cube_key_act_t */
} cube_key_evt_t;

typedef enum {
    CUBE_KEY_BOTTOM = 0,
    CUBE_KEY_POWER = 1,
} cube_key_id_t;

typedef enum {
    CUBE_KEY_CLICK = 0,
    CUBE_KEY_LONG_PRESS = 1,
} cube_key_act_t;

/* 电池/充电状态(CUBE_EVT_BATTERY payload; AXP2101 电量计 + 状态寄存器) */
typedef struct {
    uint8_t  percent;        /* 0~100; 电量计读数无效时为 0xFF, 消费方按电压兜底 */
    uint8_t  state;          /* cube_batt_state_t */
    bool     vbus_present;   /* VBUS 输入有效(充电器/USB 在位) */
    uint16_t vbat_mv;        /* 电池电压 */
    uint16_t vbus_mv;        /* VBUS 电压; 0 = 未测 */
} cube_battery_t;

typedef enum {
    CUBE_BATT_DISCHARGING = 0,   /* 无 VBUS 或电池在放电 */
    CUBE_BATT_CHARGING = 1,      /* 预充/恒流/恒压 */
    CUBE_BATT_FULL = 2,          /* 充电完成 */
    CUBE_BATT_NOT_CHARGING = 3,  /* VBUS 在位但未在充电(电量满后回充前/条件不满足) */
} cube_batt_state_t;

/* 事件回调原型: data 生命周期仅限回调期间 */
typedef void (*cube_evt_cb_t)(cube_evt_id_t id, const void *data, size_t len, void *user_ctx);

/* 订阅事件(全量订阅: 简单优先, 事件量级低频, 回调内按 ID 过滤) */
esp_err_t cube_event_subscribe(cube_evt_cb_t cb, void *user_ctx);
esp_err_t cube_event_unsubscribe(cube_evt_cb_t cb);

/* 发布事件(同步派发; data 可为 NULL) */
esp_err_t cube_event_publish(cube_evt_id_t id, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
