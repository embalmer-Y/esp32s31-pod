/*
 * session_logic.h —— 网易云登录态的判定逻辑(纯 C, 宿主可测; DESIGN.md §5.2)
 *
 * 只做"现在该干什么"的决定, 不做任何 I/O: 网络请求、cookie 落盘都由 app_session.c 的任务
 * 执行, 再把结果喂回来。调用方(单个任务)按下面的循环驱动:
 *
 *   等事件(网络上下线 / 用户点刷新 / 距下一个动作的时间到)
 *   → 有事件就喂给逻辑(tick 喂流逝的时间)
 *   → act = session_logic_next_action(&s);      取到动作后逻辑进入"忙", 直到结果喂回
 *   → 执行 act, 把结果喂回(session_logic_*_result)
 *
 * 主线(DESIGN.md §5.2): 联网后, 有保存的登录态就先向服务器确认 → 有效即已登录; 没有就取
 * 二维码 → 每 2 秒查一次扫码状态 → 授权成功后用新 cookie 取昵称并确认有效 → 落盘 → 已登录。
 * 出错(网络/接口/存储)自动重试, 等待时间逐次加长; 连续失败到头就停在出错状态, 等用户点
 * "刷新二维码"。二维码过期同样等用户点刷新。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ncm_resp.h"          /* NCM_NICK_MAX, ncm_qr_code_t(同层公开头) */

#ifdef __cplusplus
extern "C" {
#endif

#define SESSION_NICK_MAX      NCM_NICK_MAX
#define SESSION_POLL_MS       2000     /* 等扫码时多久查一次(DESIGN.md §5.2: 每 2~3 秒) */
#define SESSION_RETRY_MAX     5        /* 同一步连续失败这么多次后不再自动重试 */
#define SESSION_RETRY_MS_MAX  30000    /* 自动重试的等待上限 */

typedef enum {
    SESSION_ST_OFFLINE = 0,     /* 没网: 什么都做不了 */
    SESSION_ST_CHECKING,        /* 有保存的登录态, 正在向服务器确认它还有效 */
    SESSION_ST_LOGGED_IN,       /* 已登录(昵称可用) */
    SESSION_ST_GETTING_QR,      /* 正在取二维码 */
    SESSION_ST_WAIT_SCAN,       /* 二维码在屏上, 等用户扫 */
    SESSION_ST_SCANNED,         /* 已扫码, 等用户在手机上确认 */
    SESSION_ST_EXPIRED,         /* 二维码过期(等用户点刷新) */
    SESSION_ST_CONFIRMING,      /* 授权成功, 正在用新 cookie 取昵称 / 落盘 */
    SESSION_ST_ERROR,           /* 出错: 自动重试中, 或重试到头等用户点刷新 */
    SESSION_ST_BLOCKED,         /* 被网易云风控拒绝(扫码后服务器不给登录 cookie, 要求人机验证或换
                                 * 登录方式)。设备做不了这一步: 停下来等用户点刷新(末尾追加, 数值与
                                 * cube_login_state_t 一致) */
    SESSION_ST_COOKIE_BAD,      /* 扫码成功、服务器也下发了 cookie, 但带着它问账号信息, 服务器说没登录
                                 * (刷新一次也不行)。设备这边没有别的办法: 停下来等用户点刷新 */
} session_state_t;

typedef enum {
    SESSION_ACT_NONE = 0,
    SESSION_ACT_CHECK_ACCOUNT,  /* 用 cookie 调账号信息接口 → check_result */
    SESSION_ACT_FETCH_QR,       /* 取二维码 key → key_result */
    SESSION_ACT_POLL_QR,        /* 查扫码状态 → poll_result */
    SESSION_ACT_SAVE_COOKIE,    /* 把新 cookie 落盘 → save_result */
    SESSION_ACT_CLEAR_COOKIE,   /* 删掉失效的 cookie → clear_result */
} session_action_t;

typedef struct {
    session_state_t  state;
    session_action_t next;          /* 下一个动作(NONE = 没有待办) */
    session_action_t retry_act;     /* 出错时正在重试的那一步 */
    bool     online;
    bool     has_cookie;            /* 存储里有一条登录态 */
    bool     busy;                  /* 动作已交出去, 等结果 */
    bool     pending_new;           /* 手上有一个刚扫码拿到、还没落盘的新 cookie */
    bool     new_verified;          /* 新 cookie 已向服务器确认有效(只差落盘) */
    bool     need_clear;            /* 保存的 cookie 已失效, 要删 */
    bool     scanned;               /* 用户已经扫过当前这张码(等确认) */
    uint8_t  retries;               /* 当前这一步已连续失败几次 */
    uint32_t wait_ms;               /* 距下一个动作还要等多久(0 = 立即) */
    char     nickname[SESSION_NICK_MAX];
    uint64_t uid;
} session_logic_t;

/* has_cookie = 存储里是否有一条登录态。初始为离线, 联网后才开始 */
void session_logic_init(session_logic_t *s, bool has_cookie);

/* 网络上下线。掉线时一切作废(进行中的动作结果不再采纳); 重新联网后从头判断 */
void session_logic_net(session_logic_t *s, bool up);

/* 流逝了多少毫秒 */
void session_logic_tick(session_logic_t *s, uint32_t delta_ms);

/* 取下一个要执行的动作; 没有待办返回 NONE。取到后逻辑进入"忙": 调用方执行完必须把结果
 * 喂回对应的 *_result。不联网 / 忙 / 还没到时间 都返回 NONE */
session_action_t session_logic_next_action(session_logic_t *s);

/* ---- 各动作的结果(不是"忙"时喂进来的结果一律忽略) ----
 * ok = 这次动作的传输层是否成功(HTTP 通、响应可解析); ok 为假时后面的参数不用看 */
void session_logic_key_result(session_logic_t *s, bool ok);
void session_logic_poll_result(session_logic_t *s, bool ok, ncm_qr_code_t code);
void session_logic_check_result(session_logic_t *s, bool ok, bool logged_in,
                                const char *nickname, uint64_t uid);
void session_logic_save_result(session_logic_t *s, bool ok);
void session_logic_clear_result(session_logic_t *s, bool ok);

/* ---- 新 cookie 罐的"四步确认"(2026-11-29 从执行层挪进逻辑层, 好做宿主测试) ----
 * 刚扫码拿到的 cookie 罐逐个组合问服务器, 哪一步它说"已登录"就停(2026-11-28 实测: 新流程下发的
 * 不一定是 MUSIC_U, 它们怎么才能当登录态用还没弄清, 所以多试几步):
 *   ① 明文: 账号信息            ② 明文: 登录刷新 → 账号信息
 *   ③ weapi: 登录刷新 → 账号信息  ④ weapi: 账号信息
 * 每做完一步, 把"请求成功没有 / 服务器说登录了没有"喂进来, 它给出下一步; 停下来之后把最后一步的
 * 结果喂给 session_logic_check_result */
typedef enum {
    SESSION_STEP_DONE = 0,                 /* 停: 不再做下一步 */
    SESSION_STEP_ACCOUNT_PLAIN = 1,        /* ① */
    SESSION_STEP_REFRESH_PLAIN,            /* ② */
    SESSION_STEP_REFRESH_WEAPI,            /* ③ */
    SESSION_STEP_ACCOUNT_WEAPI,            /* ④ */
} session_check_step_t;

/* 做完 cur 这一步(请求成功 = step_ok, 服务器说已登录 = logged_in)之后该做哪一步:
 * 只有"请求成功、却还没登录"才往下走; 请求失败(交给自动重试)、已经登录、或者四步做完了都停 */
session_check_step_t session_logic_check_next(int cur, bool step_ok, bool logged_in);

/* 用户点"刷新二维码":
 *   等扫码 / 已扫码 / 过期: 丢掉当前这张码, 重新取一张;
 *   出错: 立刻重来出错的那一步 —— 涉及 cookie 的三步(确认 / 落盘 / 删除)重来原步骤, 不让
 *         用户为一个可能还有效的、或刚扫码换来的登录态重新扫码; 取码 / 查码两步换新码。
 * 返回是否接受(不联网 / 忙 / 已登录 / 正在取码或确认 / 没网时不接受) */
bool session_logic_refresh(session_logic_t *s);

/* 登录态已被清除(退出登录, 或存储里的那条删掉了): 回到取二维码 */
void session_logic_forget(session_logic_t *s);

/* "刷新二维码"按钮该不该出现: 过期, 或出错且已不再自动重试 */
bool session_logic_can_refresh(const session_logic_t *s);
/* 出错状态里还在自动重试 */
bool session_logic_retrying(const session_logic_t *s);

/* CLI 用的短词 / 给人看的文案(屏幕用短文案, buf 至少 48 字节) */
const char *session_state_word(session_state_t st);
void session_state_text(const session_logic_t *s, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
