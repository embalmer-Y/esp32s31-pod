/*
 * session_logic.c —— 网易云登录态的判定逻辑实现(契约见 session_logic.h)
 */
#include "session_logic.h"

#include <stdio.h>
#include <string.h>

static void set_state(session_logic_t *s, session_state_t st, session_action_t next)
{
    s->state = st;
    s->next = next;
}

/* 一个动作对应的"干活中"状态 */
static void schedule(session_logic_t *s, session_action_t act)
{
    switch (act) {
    case SESSION_ACT_FETCH_QR:
        set_state(s, SESSION_ST_GETTING_QR, act);
        break;
    case SESSION_ACT_POLL_QR:
        set_state(s, s->scanned ? SESSION_ST_SCANNED : SESSION_ST_WAIT_SCAN, act);
        break;
    case SESSION_ACT_CHECK_ACCOUNT:
        set_state(s, s->pending_new ? SESSION_ST_CONFIRMING : SESSION_ST_CHECKING, act);
        break;
    case SESSION_ACT_SAVE_COOKIE:
        set_state(s, SESSION_ST_CONFIRMING, act);
        break;
    case SESSION_ACT_CLEAR_COOKIE:
        set_state(s, SESSION_ST_CHECKING, act);
        break;
    default:
        break;
    }
}

/* 联网后(或重新联网后)从哪里开始: 先把手上的事做完, 再看存储里有没有登录态 */
static void start_flow(session_logic_t *s)
{
    s->retries = 0;
    s->wait_ms = 0;
    if (s->pending_new) {
        set_state(s, SESSION_ST_CONFIRMING,
                  s->new_verified ? SESSION_ACT_SAVE_COOKIE : SESSION_ACT_CHECK_ACCOUNT);
    } else if (s->need_clear) {
        set_state(s, SESSION_ST_CHECKING, SESSION_ACT_CLEAR_COOKIE);
    } else if (s->has_cookie) {
        set_state(s, SESSION_ST_CHECKING, SESSION_ACT_CHECK_ACCOUNT);
    } else {
        set_state(s, SESSION_ST_GETTING_QR, SESSION_ACT_FETCH_QR);
    }
}

/* 某一步失败: 自动重试, 等待时间逐次加长(2, 4, 8, 16, 30 秒); 到头就停在出错状态等用户 */
static void fail(session_logic_t *s, session_action_t act)
{
    s->retry_act = act;
    if (s->retries >= SESSION_RETRY_MAX) {
        s->wait_ms = 0;
        set_state(s, SESSION_ST_ERROR, SESSION_ACT_NONE);
        return;
    }
    s->retries++;
    uint32_t w = SESSION_POLL_MS;
    for (uint8_t i = 1; i < s->retries; i++) {
        w = (w > SESSION_RETRY_MS_MAX / 2) ? SESSION_RETRY_MS_MAX : w * 2;
    }
    s->wait_ms = w;
    set_state(s, SESSION_ST_ERROR, act);
}

/* 进入"等扫码": 过一会儿查一次 */
static void wait_then_poll(session_logic_t *s)
{
    s->scanned = false;
    s->retries = 0;
    s->wait_ms = SESSION_POLL_MS;
    set_state(s, SESSION_ST_WAIT_SCAN, SESSION_ACT_POLL_QR);
}

void session_logic_init(session_logic_t *s, bool has_cookie)
{
    memset(s, 0, sizeof(*s));
    s->has_cookie = has_cookie;
    s->state = SESSION_ST_OFFLINE;
}

void session_logic_net(session_logic_t *s, bool up)
{
    if (up == s->online) return;
    s->online = up;
    s->busy = false;                 /* 进行中的动作作废: 它的结果不再采纳 */
    if (!up) {
        set_state(s, SESSION_ST_OFFLINE, SESSION_ACT_NONE);
        return;
    }
    start_flow(s);
}

void session_logic_tick(session_logic_t *s, uint32_t delta_ms)
{
    if (s->wait_ms == 0) return;
    s->wait_ms = (s->wait_ms > delta_ms) ? s->wait_ms - delta_ms : 0;
}

session_action_t session_logic_next_action(session_logic_t *s)
{
    if (s->busy || !s->online || s->wait_ms > 0 || s->next == SESSION_ACT_NONE) {
        return SESSION_ACT_NONE;
    }
    s->busy = true;
    if (s->state == SESSION_ST_ERROR) schedule(s, s->next);   /* 自动重试: 回到干活的状态 */
    return s->next;
}

void session_logic_key_result(session_logic_t *s, bool ok)
{
    if (!s->busy) return;
    s->busy = false;
    if (ok) {
        wait_then_poll(s);
    } else {
        fail(s, SESSION_ACT_FETCH_QR);
    }
}

void session_logic_poll_result(session_logic_t *s, bool ok, ncm_qr_code_t code)
{
    if (!s->busy) return;
    s->busy = false;
    if (!ok) {
        fail(s, SESSION_ACT_POLL_QR);
        return;
    }
    switch (code) {
    case NCM_QR_WAIT_SCAN:
        wait_then_poll(s);
        break;
    case NCM_QR_SCANNED:
        s->scanned = true;
        s->retries = 0;
        s->wait_ms = SESSION_POLL_MS;
        set_state(s, SESSION_ST_SCANNED, SESSION_ACT_POLL_QR);
        break;
    case NCM_QR_AUTHED:
        /* 授权成功: 先用这个新 cookie 取昵称并确认它有效, 再落盘 */
        s->pending_new = true;
        s->new_verified = false;
        s->retries = 0;
        s->wait_ms = 0;
        set_state(s, SESSION_ST_CONFIRMING, SESSION_ACT_CHECK_ACCOUNT);
        break;
    case NCM_QR_EXPIRED:
        s->retries = 0;
        s->wait_ms = 0;
        set_state(s, SESSION_ST_EXPIRED, SESSION_ACT_NONE);
        break;
    case NCM_QR_VERIFY:
        /* 风控: 再查也是同样的答复, 不重试; 也不要再自动取码(每扫一次都是一次被拒的登录) */
        s->retries = 0;
        s->wait_ms = 0;
        set_state(s, SESSION_ST_BLOCKED, SESSION_ACT_NONE);
        break;
    default:
        fail(s, SESSION_ACT_POLL_QR);
        break;
    }
}

session_check_step_t session_logic_check_next(int cur, bool step_ok, bool logged_in)
{
    if (!(step_ok && !logged_in)) return SESSION_STEP_DONE;   /* 请求失败, 或者已经登录: 停 */
    if (cur < SESSION_STEP_ACCOUNT_PLAIN || cur >= SESSION_STEP_ACCOUNT_WEAPI) return SESSION_STEP_DONE;
    return (session_check_step_t)(cur + 1);
}

void session_logic_check_result(session_logic_t *s, bool ok, bool logged_in,
                                const char *nickname, uint64_t uid)
{
    if (!s->busy) return;
    s->busy = false;
    if (!ok) {
        fail(s, SESSION_ACT_CHECK_ACCOUNT);
        return;
    }
    s->retries = 0;
    s->wait_ms = 0;
    if (logged_in) {
        snprintf(s->nickname, sizeof(s->nickname), "%s", nickname != NULL ? nickname : "");
        s->uid = uid;
        if (s->pending_new) {
            s->new_verified = true;
            set_state(s, SESSION_ST_CONFIRMING, SESSION_ACT_SAVE_COOKIE);
        } else {
            set_state(s, SESSION_ST_LOGGED_IN, SESSION_ACT_NONE);
        }
        return;
    }
    if (s->pending_new) {
        /* 扫码成功但拿到的那组 cookie 不算登录: 丢掉, 停下来如实告诉用户。
         * 不自动去取新码 —— 再扫一次多半还是这样, 那是用户的账号在替我们试错 */
        s->pending_new = false;
        s->new_verified = false;
        set_state(s, SESSION_ST_COOKIE_BAD, SESSION_ACT_NONE);
    } else {
        /* 保存的登录态失效: 删掉它, 回到扫码 */
        s->need_clear = true;
        set_state(s, SESSION_ST_CHECKING, SESSION_ACT_CLEAR_COOKIE);
    }
}

void session_logic_save_result(session_logic_t *s, bool ok)
{
    if (!s->busy) return;
    s->busy = false;
    if (ok) {
        s->has_cookie = true;
        s->pending_new = false;
        s->new_verified = false;
        s->retries = 0;
        s->wait_ms = 0;
        set_state(s, SESSION_ST_LOGGED_IN, SESSION_ACT_NONE);
    } else {
        fail(s, SESSION_ACT_SAVE_COOKIE);
    }
}

void session_logic_clear_result(session_logic_t *s, bool ok)
{
    if (!s->busy) return;
    s->busy = false;
    /* 删除失败也当作没有: 那一条已经失效, 留着也解不开用不上, 下次确认还会走到这里再删 */
    (void)ok;
    s->need_clear = false;
    s->has_cookie = false;
    s->nickname[0] = 0;
    s->uid = 0;
    s->retries = 0;
    s->wait_ms = 0;
    set_state(s, SESSION_ST_GETTING_QR, SESSION_ACT_FETCH_QR);
}

bool session_logic_refresh(session_logic_t *s)
{
    if (!s->online || s->busy) return false;
    if (s->state == SESSION_ST_ERROR) {
        /* 出错状态下的"刷新" = 立刻重来。涉及 cookie 的三步(确认 / 落盘 / 删除)重来原步骤:
         * 手上可能有用户已经扫过码换来的、或者原本就有效的登录态, 不能让他重新扫码。
         * 取码 / 查码这两步换成新取一张码(旧的可能已被服务器作废) */
        switch (s->retry_act) {
        case SESSION_ACT_CHECK_ACCOUNT:
        case SESSION_ACT_SAVE_COOKIE:
        case SESSION_ACT_CLEAR_COOKIE:
            s->retries = 0;
            s->wait_ms = 0;
            schedule(s, s->retry_act);
            return true;
        default:
            break;
        }
    }
    switch (s->state) {
    case SESSION_ST_WAIT_SCAN:
    case SESSION_ST_SCANNED:
    case SESSION_ST_EXPIRED:
    case SESSION_ST_BLOCKED:
    case SESSION_ST_COOKIE_BAD:
    case SESSION_ST_ERROR:
        break;
    default:
        return false;
    }
    s->pending_new = false;
    s->new_verified = false;
    s->scanned = false;
    s->retries = 0;
    s->wait_ms = 0;
    set_state(s, SESSION_ST_GETTING_QR, SESSION_ACT_FETCH_QR);
    return true;
}

void session_logic_forget(session_logic_t *s)
{
    s->has_cookie = false;                    /* 调用方已经把存储里的那一条删掉了 */
    s->pending_new = false;
    s->new_verified = false;
    s->need_clear = false;
    s->scanned = false;
    s->busy = false;
    s->retries = 0;
    s->wait_ms = 0;
    s->nickname[0] = 0;
    s->uid = 0;
    if (s->online) {
        set_state(s, SESSION_ST_GETTING_QR, SESSION_ACT_FETCH_QR);
    } else {
        set_state(s, SESSION_ST_OFFLINE, SESSION_ACT_NONE);
    }
}

bool session_logic_can_refresh(const session_logic_t *s)
{
    if (!s->online || s->busy) return false;
    return s->state == SESSION_ST_EXPIRED || s->state == SESSION_ST_BLOCKED ||
           s->state == SESSION_ST_COOKIE_BAD ||
           (s->state == SESSION_ST_ERROR && s->next == SESSION_ACT_NONE);
}

bool session_logic_retrying(const session_logic_t *s)
{
    return s->state == SESSION_ST_ERROR && s->next != SESSION_ACT_NONE;
}

const char *session_state_word(session_state_t st)
{
    switch (st) {
    case SESSION_ST_OFFLINE:    return "offline";
    case SESSION_ST_CHECKING:   return "checking";
    case SESSION_ST_LOGGED_IN:  return "logged_in";
    case SESSION_ST_GETTING_QR: return "getting_qr";
    case SESSION_ST_WAIT_SCAN:  return "wait_scan";
    case SESSION_ST_SCANNED:    return "scanned";
    case SESSION_ST_EXPIRED:    return "expired";
    case SESSION_ST_CONFIRMING: return "confirming";
    case SESSION_ST_ERROR:      return "error";
    case SESSION_ST_BLOCKED:    return "blocked";
    case SESSION_ST_COOKIE_BAD: return "cookie_bad";
    default:                    return "?";
    }
}

void session_state_text(const session_logic_t *s, char *buf, size_t cap)
{
    const char *t;
    switch (s->state) {
    case SESSION_ST_OFFLINE:     t = "网络未连接"; break;
    case SESSION_ST_CHECKING:    t = "正在登录…"; break;
    case SESSION_ST_LOGGED_IN:   t = "登录成功"; break;
    case SESSION_ST_GETTING_QR:  t = "正在获取二维码…"; break;
    case SESSION_ST_WAIT_SCAN:   t = "等待扫码…"; break;
    case SESSION_ST_SCANNED:     t = "已扫码, 请在手机上确认"; break;
    case SESSION_ST_EXPIRED:     t = "二维码已过期"; break;
    case SESSION_ST_CONFIRMING:  t = "登录成功, 正在确认…"; break;
    case SESSION_ST_BLOCKED:     t = "网易云要求安全验证, 暂时无法登录"; break;
    case SESSION_ST_COOKIE_BAD:  t = "已扫码, 但设备没能登录"; break;
    default:                     t = session_logic_retrying(s) ? "网络出错, 正在重试…" : "连接失败"; break;
    }
    snprintf(buf, cap, "%s", t);
}
