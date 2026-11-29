/*
 * test_session_logic.c —— 网易云登录态判定逻辑回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_session -I firmware/components/app_ncm/include \
 *       -o /tmp/test_session_logic \
 *       firmware/components/app_session/test/test_session_logic.c \
 *       firmware/components/app_session/session_logic.c \
 *   && /tmp/test_session_logic
 *
 * 覆盖: 完整扫码登录主线(取码 → 2 秒后查码 → 801/802/803 → 用新 cookie 确认 → 落盘 → 已登录)、
 * 开机带着登录态(有效直接登录 / 失效则删除后回到扫码)、过期、出错自动重试(等待时间逐次
 * 加长、到头停止、按钮出现)、出错后的刷新(涉及 cookie 的步骤重来原步骤, 取码/查码换新码)、
 * 扫码拿到的 cookie 无效时丢弃、落盘失败重试、掉线(进行中的结果作废、重新联网后的起点)、
 * 忙碌时不接受第二个结果、刷新的接受条件、退出登录、计时边界、文案。
 */
#include <stdio.h>
#include <string.h>

#include "session_logic.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

/* 取下一个动作并核对类型 */
static void take(session_logic_t *s, session_action_t want, const char *msg)
{
    session_action_t a = session_logic_next_action(s);
    if (a != want) {
        printf("  FAIL %s:%d %s: 动作是 %d, 应为 %d\n", __FILE__, __LINE__, msg, (int)a, (int)want);
        s_fail++;
    }
}

/* 把等待时间走完(每次 100ms) */
static void drain(session_logic_t *s)
{
    for (int i = 0; i < 1000 && s->wait_ms > 0; i++) session_logic_tick(s, 100);
}

/* 一路走到"二维码在屏上, 等扫码" */
static void to_wait_scan(session_logic_t *s)
{
    session_logic_net(s, true);
    take(s, SESSION_ACT_FETCH_QR, "联网后先取码");
    session_logic_key_result(s, true);
}

/* 一路走到"授权成功, 等确认" */
static void to_confirming(session_logic_t *s)
{
    to_wait_scan(s);
    drain(s);
    take(s, SESSION_ACT_POLL_QR, "2 秒后查码");
    session_logic_poll_result(s, true, NCM_QR_AUTHED);
    CHECK(s->state == SESSION_ST_CONFIRMING && s->pending_new, "803: 进入确认");
}

/* ==================== 主线 ==================== */
static void test_full_login(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    CHECK(s.state == SESSION_ST_OFFLINE && !s.online, "初始: 离线");
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "离线时没有动作");
    CHECK(!session_logic_can_refresh(&s), "离线时不出按钮");

    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "没有登录态: 联网后取码");
    CHECK(s.state == SESSION_ST_GETTING_QR && s.busy, "取码中: 忙");
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "忙时不重复派发");
    CHECK(!session_logic_refresh(&s), "忙时不接受刷新");
    CHECK(!session_logic_can_refresh(&s), "忙时不出按钮");

    session_logic_key_result(&s, true);
    CHECK(s.state == SESSION_ST_WAIT_SCAN && !s.busy, "取到码: 等扫码");
    CHECK(s.wait_ms == SESSION_POLL_MS && s.wait_ms == 2000, "2 秒后查第一次");
    CHECK(!session_logic_can_refresh(&s), "等扫码时不出按钮(DESIGN: 过期或失败才出现)");

    session_logic_tick(&s, 1999);
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "还差 1ms: 不查");
    session_logic_tick(&s, 1);
    take(&s, SESSION_ACT_POLL_QR, "到点: 查码");
    session_logic_poll_result(&s, true, NCM_QR_WAIT_SCAN);
    CHECK(s.state == SESSION_ST_WAIT_SCAN && s.wait_ms == SESSION_POLL_MS && !s.scanned,
          "801: 继续等扫码");

    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "再过 2 秒: 再查");
    session_logic_poll_result(&s, true, NCM_QR_SCANNED);
    CHECK(s.state == SESSION_ST_SCANNED && s.scanned, "802: 已扫码待确认");

    session_logic_poll_result(&s, true, NCM_QR_SCANNED);
    CHECK(s.state == SESSION_ST_SCANNED && s.scanned, "802: 已扫码待确认");

    /* 已扫码后又回到 801(用户取消了): 忘掉"已扫码", 回到等待扫码 */
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "已扫码后继续查");
    session_logic_poll_result(&s, true, NCM_QR_WAIT_SCAN);
    CHECK(s.state == SESSION_ST_WAIT_SCAN && !s.scanned && s.wait_ms == SESSION_POLL_MS,
          "802 之后又 801: 回到等待扫码");

    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "继续查");
    session_logic_poll_result(&s, true, NCM_QR_AUTHED);
    CHECK(s.state == SESSION_ST_CONFIRMING && s.next == SESSION_ACT_CHECK_ACCOUNT,
          "803: 先用新 cookie 确认");
    CHECK(s.pending_new && !s.new_verified && !s.has_cookie, "803: 新 cookie 未确认、未落盘");
    CHECK(s.wait_ms == 0, "803: 立即确认, 不等");

    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认新 cookie");
    session_logic_check_result(&s, true, true, "小明", 123456);
    CHECK(s.state == SESSION_ST_CONFIRMING && s.next == SESSION_ACT_SAVE_COOKIE,
          "新 cookie 有效: 去落盘");
    CHECK(s.new_verified && s.pending_new && strcmp(s.nickname, "小明") == 0 && s.uid == 123456,
          "昵称与 uid 记下");
    CHECK(!s.has_cookie, "落盘之前还不算有登录态");

    take(&s, SESSION_ACT_SAVE_COOKIE, "落盘");
    session_logic_save_result(&s, true);
    CHECK(s.state == SESSION_ST_LOGGED_IN && s.has_cookie, "落盘成功: 已登录");
    CHECK(!s.pending_new && !s.new_verified && !s.busy, "落盘后临时 cookie 交出去");
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "已登录: 没有动作");
    CHECK(!session_logic_can_refresh(&s), "已登录: 不出按钮");
}

/* ==================== 开机带着登录态 ==================== */
static void test_boot_with_cookie(void)
{
    session_logic_t s;
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "有登录态: 先确认");
    CHECK(s.state == SESSION_ST_CHECKING, "确认中");
    session_logic_check_result(&s, true, true, "老用户", 7);
    CHECK(s.state == SESSION_ST_LOGGED_IN && s.has_cookie, "有效: 直接登录, 不落盘");
    CHECK(!s.pending_new && strcmp(s.nickname, "老用户") == 0 && s.uid == 7, "昵称与 uid 记下");

    /* 失效: 删掉, 回到扫码 */
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "重新联网: 再确认");
    session_logic_check_result(&s, true, false, NULL, 0);
    CHECK(s.state == SESSION_ST_CHECKING && s.next == SESSION_ACT_CLEAR_COOKIE && s.need_clear,
          "失效: 去删除");
    CHECK(s.has_cookie, "删除之前登录态还在");
    take(&s, SESSION_ACT_CLEAR_COOKIE, "删除失效的登录态");
    session_logic_clear_result(&s, true);
    CHECK(s.state == SESSION_ST_GETTING_QR && !s.has_cookie && !s.need_clear,
          "删掉后: 回到取码");
    CHECK(s.nickname[0] == 0 && s.uid == 0, "删掉后昵称清空");
    take(&s, SESSION_ACT_FETCH_QR, "接着取码");

    /* 删除失败也当作没有(下次确认还会走到这里) */
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "没有登录态: 取码");
    session_logic_key_result(&s, false);       /* 走到出错, 再用 forget 清场 */
    session_logic_net(&s, false);               /* 掉线时进行中的作废 */
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "再确认");
    session_logic_check_result(&s, true, false, NULL, 0);
    take(&s, SESSION_ACT_CLEAR_COOKIE, "删除");
    session_logic_clear_result(&s, false);
    CHECK(s.state == SESSION_ST_GETTING_QR && !s.has_cookie, "删除失败: 仍当作没有, 去取码");
}

/* ==================== 过期 ==================== */
static void test_expired(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    to_wait_scan(&s);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    session_logic_poll_result(&s, true, NCM_QR_EXPIRED);
    CHECK(s.state == SESSION_ST_EXPIRED && s.next == SESSION_ACT_NONE, "800: 过期, 不再自动查");
    CHECK(s.wait_ms == 0 && session_logic_next_action(&s) == SESSION_ACT_NONE, "过期: 无动作");
    CHECK(session_logic_can_refresh(&s), "过期: 出按钮");
    CHECK(session_logic_refresh(&s), "过期: 接受刷新");
    CHECK(s.state == SESSION_ST_GETTING_QR, "刷新: 重新取码");
    take(&s, SESSION_ACT_FETCH_QR, "刷新后取码");

    /* 过期后掉线再联网: 重新取码(不是停在过期) */
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "过期后重新联网: 取码");
}

/* ==================== 出错与自动重试 ==================== */
static void test_retry_backoff(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "取码");
    session_logic_key_result(&s, false);
    CHECK(s.state == SESSION_ST_ERROR && session_logic_retrying(&s), "取码失败: 出错, 自动重试中");
    CHECK(s.wait_ms == 2000 && s.retries == 1, "第 1 次失败: 等 2 秒");
    CHECK(!session_logic_can_refresh(&s), "自动重试中: 不出按钮");

    /* 一共自动重试 5 次: 等待依次 2, 4, 8, 16, 30 秒; 第 6 次失败后停止 */
    const uint32_t waits[] = { 4000, 8000, 16000, 30000 };
    for (int i = 0; i < 4; i++) {
        drain(&s);
        take(&s, SESSION_ACT_FETCH_QR, "到点: 重试取码");
        CHECK(s.state == SESSION_ST_GETTING_QR && !session_logic_retrying(&s), "重试中: 显示取码");
        session_logic_key_result(&s, false);
        CHECK(s.state == SESSION_ST_ERROR && s.wait_ms == waits[i] && session_logic_retrying(&s),
              "又失败: 等待时间逐次加长");
    }
    CHECK(s.retries == 5, "连败 5 次");
    CHECK(s.wait_ms == 30000, "第 5 次失败: 等待封顶 30 秒(不是 32 秒)");
    drain(&s);
    take(&s, SESSION_ACT_FETCH_QR, "最后一次自动重试(第 5 次)");
    session_logic_key_result(&s, false);       /* 第 6 次失败 */
    CHECK(s.state == SESSION_ST_ERROR && !session_logic_retrying(&s), "重试到头: 停止自动重试");
    CHECK(s.next == SESSION_ACT_NONE && s.wait_ms == 0, "到头: 无待办");
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "到头: 不再派发");
    CHECK(session_logic_can_refresh(&s), "到头: 出按钮");

    CHECK(session_logic_refresh(&s), "到头: 接受刷新");
    CHECK(s.state == SESSION_ST_GETTING_QR && s.retries == 0, "取码出错: 刷新 = 换新码");
    take(&s, SESSION_ACT_FETCH_QR, "刷新后取码");
    session_logic_key_result(&s, true);
    CHECK(s.state == SESSION_ST_WAIT_SCAN, "换码成功: 恢复正常, 计数清零");
}

static void test_poll_retry_keeps_scanned(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    to_wait_scan(&s);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    session_logic_poll_result(&s, true, NCM_QR_SCANNED);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "再查");
    session_logic_poll_result(&s, false, NCM_QR_OTHER);     /* 传输失败 */
    CHECK(s.state == SESSION_ST_ERROR && s.retry_act == SESSION_ACT_POLL_QR && s.scanned,
          "查码失败: 重试的是查码, 记得已扫码");
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "重试查码");
    CHECK(s.state == SESSION_ST_SCANNED, "重试中仍显示已扫码(不是回到等待扫码)");
    session_logic_poll_result(&s, true, NCM_QR_SCANNED);
    CHECK(s.state == SESSION_ST_SCANNED && s.wait_ms == SESSION_POLL_MS, "恢复正常");

    /* 服务器回了不认识的码: 按出错处理; 重试时仍记得用户已经扫过码 */
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "再查");
    session_logic_poll_result(&s, true, NCM_QR_OTHER);
    CHECK(s.state == SESSION_ST_ERROR && session_logic_retrying(&s) &&
          s.retry_act == SESSION_ACT_POLL_QR, "不认识的码: 出错重试, 重试的仍是查码");
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "重试查码");
    CHECK(s.state == SESSION_ST_SCANNED, "重试时仍显示已扫码");

    /* 从没扫过码就出错: 重试时显示等待扫码 */
    session_logic_init(&s, false);
    to_wait_scan(&s);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    session_logic_poll_result(&s, false, NCM_QR_OTHER);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "重试查码");
    CHECK(s.state == SESSION_ST_WAIT_SCAN && !s.scanned, "没扫过码: 重试时显示等待扫码");
}

static void test_refresh_after_cookie_errors(void)
{
    session_logic_t s;

    /* 确认新 cookie 时网络出错: 新 cookie 留着, 重试确认; 到头后刷新也是重来确认 */
    session_logic_init(&s, false);
    to_confirming(&s);
    for (int i = 0; i < 6; i++) {
        take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认新 cookie");
        session_logic_check_result(&s, false, false, NULL, 0);
        drain(&s);
    }
    CHECK(s.state == SESSION_ST_ERROR && !session_logic_retrying(&s), "确认连败到头");
    CHECK(s.pending_new, "到头也留着扫码换来的 cookie");
    CHECK(session_logic_can_refresh(&s) && session_logic_refresh(&s), "刷新");
    CHECK(s.state == SESSION_ST_CONFIRMING && s.next == SESSION_ACT_CHECK_ACCOUNT && s.pending_new,
          "刷新 = 重来确认, 不让用户重新扫码");
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "重来确认");
    session_logic_check_result(&s, true, true, "n", 1);
    take(&s, SESSION_ACT_SAVE_COOKIE, "确认成功: 落盘");

    /* 落盘失败: 重试落盘(自动 2 次后成功) */
    session_logic_save_result(&s, false);
    CHECK(s.state == SESSION_ST_ERROR && s.retry_act == SESSION_ACT_SAVE_COOKIE && s.pending_new &&
          s.new_verified, "落盘失败: 新 cookie 还在");
    drain(&s);
    take(&s, SESSION_ACT_SAVE_COOKIE, "重试落盘");
    session_logic_save_result(&s, false);
    CHECK(session_logic_refresh(&s), "落盘出错中: 接受刷新");
    CHECK(s.state == SESSION_ST_CONFIRMING && s.next == SESSION_ACT_SAVE_COOKIE && s.pending_new,
          "刷新 = 重来落盘");
    take(&s, SESSION_ACT_SAVE_COOKIE, "重来落盘");
    session_logic_save_result(&s, true);
    CHECK(s.state == SESSION_ST_LOGGED_IN && s.has_cookie, "落盘成功: 已登录");

    /* 开机带着登录态但确认一直失败(比如网其实没通): 刷新 = 重来确认, 不强制扫码 */
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    for (int i = 0; i < 6; i++) {
        take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认登录态");
        session_logic_check_result(&s, false, false, NULL, 0);
        drain(&s);
    }
    CHECK(s.state == SESSION_ST_ERROR && session_logic_can_refresh(&s), "确认连败到头");
    CHECK(session_logic_refresh(&s), "刷新");
    CHECK(s.state == SESSION_ST_CHECKING && s.next == SESSION_ACT_CHECK_ACCOUNT && s.has_cookie,
          "刷新 = 重来确认已保存的登录态");
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "重来确认");
}

static void test_authed_but_invalid(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    to_confirming(&s);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认新 cookie");
    session_logic_check_result(&s, true, false, NULL, 0);
    CHECK(!s.pending_new && !s.new_verified, "扫码成功但那组 cookie 不算登录: 丢掉");
    CHECK(s.state == SESSION_ST_COOKIE_BAD && s.next == SESSION_ACT_NONE && !s.busy,
          "停在\"已扫码, 但设备没能登录\"");
    CHECK(s.wait_ms == 0 && !session_logic_retrying(&s), "不自动重试, 也不自动去取新码(不让用户反复扫)");
    for (int i = 0; i < 50; i++) {
        session_logic_tick(&s, 1000);
        CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "时间再久也不动");
    }
    CHECK(session_logic_can_refresh(&s), "出\"刷新二维码\"按钮(由用户决定要不要再试)");
    CHECK(strcmp(session_state_word(s.state), "cookie_bad") == 0, "短词");
    char msg[48];
    session_state_text(&s, msg, sizeof(msg));
    CHECK(strcmp(msg, "已扫码, 但设备没能登录") == 0, "如实告诉用户");
    CHECK(session_logic_refresh(&s), "接受刷新");
    CHECK(s.state == SESSION_ST_GETTING_QR && s.next == SESSION_ACT_FETCH_QR, "刷新 = 重新取码");
    take(&s, SESSION_ACT_FETCH_QR, "刷新后取码");

    /* 掉线再联网: 重新开始 */
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "重新联网: 重新取码");
}

/* ==================== 被风控拒绝(2026-11-28 用户实测: 扫码后返回 8821) ==================== */
static void test_blocked(void)
{
    session_logic_t s;
    session_logic_init(&s, false);
    to_wait_scan(&s);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    session_logic_poll_result(&s, true, NCM_QR_VERIFY);
    CHECK(s.state == SESSION_ST_BLOCKED && s.next == SESSION_ACT_NONE && !s.busy,
          "风控: 进入\"被拒绝\", 不再有待办");
    CHECK(s.wait_ms == 0 && !session_logic_retrying(&s), "风控: 不自动重试(每扫一次都是一次被拒的登录)");
    /* 过多久都不动 */
    for (int i = 0; i < 50; i++) {
        session_logic_tick(&s, 1000);
        CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "风控: 时间再久也不自动重试");
    }
    CHECK(s.state == SESSION_ST_BLOCKED, "风控: 状态不变");
    CHECK(session_logic_can_refresh(&s), "风控: 出\"刷新二维码\"按钮(由用户决定要不要再试)");
    CHECK(strcmp(session_state_word(s.state), "blocked") == 0, "风控: 短词");
    char msg[48];
    session_state_text(&s, msg, sizeof(msg));
    CHECK(strcmp(msg, "网易云要求安全验证, 暂时无法登录") == 0, "风控: 如实告诉用户原因");
    CHECK(session_logic_refresh(&s), "风控: 接受刷新");
    CHECK(s.state == SESSION_ST_GETTING_QR && s.next == SESSION_ACT_FETCH_QR, "风控: 刷新 = 重新取码");
    take(&s, SESSION_ACT_FETCH_QR, "刷新后取码");

    /* 掉线再联网: 不停在"被拒绝", 重新开始(会再取一次码 —— 下一次扫码仍可能被拒) */
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "重新联网: 重新取码");
}

/* ==================== 掉线 ==================== */
static void test_offline(void)
{
    session_logic_t s;

    /* 等扫码时掉线: 进行中的结果作废; 重新联网后重新取码 */
    session_logic_init(&s, false);
    to_wait_scan(&s);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码(进行中)");
    session_logic_net(&s, false);
    CHECK(s.state == SESSION_ST_OFFLINE && !s.online && !s.busy, "掉线: 离线, 进行中的作废");
    session_logic_poll_result(&s, true, NCM_QR_AUTHED);      /* 迟到的结果 */
    CHECK(s.state == SESSION_ST_OFFLINE && !s.pending_new, "掉线后迟到的结果不采纳");
    CHECK(session_logic_next_action(&s) == SESSION_ACT_NONE, "离线: 无动作");
    session_logic_net(&s, false);
    CHECK(s.state == SESSION_ST_OFFLINE, "已经离线再掉线: 无变化");
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "重新联网: 重新取码");
    session_logic_net(&s, true);
    CHECK(s.state == SESSION_ST_GETTING_QR && s.busy, "已经联网再联网: 无变化(不重来)");

    /* 带着登录态掉线再联网: 重新确认 */
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认");
    session_logic_check_result(&s, true, true, "a", 1);
    CHECK(s.state == SESSION_ST_LOGGED_IN, "已登录");
    session_logic_net(&s, false);
    CHECK(s.state == SESSION_ST_OFFLINE && s.has_cookie, "已登录时掉线: 离线, 登录态还在");
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "重新联网: 重新确认");

    /* 授权成功后掉线: 重新联网后接着确认新 cookie(不让用户重新扫) */
    session_logic_init(&s, false);
    to_confirming(&s);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认(进行中)");
    session_logic_net(&s, false);
    session_logic_check_result(&s, true, true, "x", 1);      /* 迟到: 不采纳 */
    CHECK(s.state == SESSION_ST_OFFLINE && !s.new_verified, "迟到的确认不采纳");
    session_logic_net(&s, true);
    CHECK(s.state == SESSION_ST_CONFIRMING && s.pending_new, "重新联网: 接着确认新 cookie");
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "接着确认");
    session_logic_check_result(&s, true, true, "x", 1);
    take(&s, SESSION_ACT_SAVE_COOKIE, "落盘(进行中)");
    session_logic_net(&s, false);
    session_logic_save_result(&s, true);                     /* 迟到: 不采纳 */
    CHECK(!s.has_cookie && s.new_verified, "迟到的落盘结果不采纳");
    session_logic_net(&s, true);
    CHECK(s.state == SESSION_ST_CONFIRMING && s.next == SESSION_ACT_SAVE_COOKIE,
          "重新联网: 接着落盘(已确认过, 不再确认)");
    take(&s, SESSION_ACT_SAVE_COOKIE, "接着落盘");

    /* 失效待删时掉线: 重新联网后接着删 */
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认");
    session_logic_check_result(&s, true, false, NULL, 0);
    session_logic_net(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_CLEAR_COOKIE, "重新联网: 接着删");
}

/* ==================== 杂项 ==================== */
static void test_misc(void)
{
    session_logic_t s;

    /* 不忙时喂进来的结果一律忽略 */
    session_logic_init(&s, false);
    session_logic_key_result(&s, true);
    session_logic_poll_result(&s, true, NCM_QR_AUTHED);
    session_logic_check_result(&s, true, true, "n", 1);
    session_logic_save_result(&s, true);
    session_logic_clear_result(&s, true);
    CHECK(s.state == SESSION_ST_OFFLINE && !s.busy && !s.has_cookie && !s.pending_new &&
          s.nickname[0] == 0, "不忙时的结果: 全部忽略");

    /* 刷新的接受条件 */
    session_logic_init(&s, false);
    CHECK(!session_logic_refresh(&s), "离线: 不接受刷新");
    session_logic_net(&s, true);
    CHECK(!session_logic_refresh(&s), "取码中: 不接受刷新");
    take(&s, SESSION_ACT_FETCH_QR, "取码");
    session_logic_key_result(&s, true);
    CHECK(session_logic_refresh(&s), "等扫码: 接受刷新(换码)");
    take(&s, SESSION_ACT_FETCH_QR, "换码");
    session_logic_key_result(&s, true);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    /* 查码进行中: 状态显示"等扫码", 但逻辑是忙的 —— 这时刷新必须拒绝, 否则进行中的查码
     * 结果会和新的取码搅在一起 */
    CHECK(s.state == SESSION_ST_WAIT_SCAN && s.busy, "查码进行中: 显示等扫码且忙");
    CHECK(!session_logic_refresh(&s), "查码进行中(忙): 不接受刷新");
    CHECK(!session_logic_can_refresh(&s), "查码进行中(忙): 不出按钮");
    CHECK(s.state == SESSION_ST_WAIT_SCAN && s.next == SESSION_ACT_POLL_QR, "查码进行中: 不被打断");
    session_logic_poll_result(&s, true, NCM_QR_SCANNED);
    CHECK(session_logic_refresh(&s), "已扫码: 接受刷新(换码)");
    CHECK(!s.scanned, "换码后: 忘掉已扫码");
    take(&s, SESSION_ACT_FETCH_QR, "换码");
    session_logic_key_result(&s, true);
    drain(&s);
    take(&s, SESSION_ACT_POLL_QR, "查码");
    session_logic_poll_result(&s, true, NCM_QR_AUTHED);
    CHECK(!session_logic_refresh(&s), "确认中: 不接受刷新");
    take(&s, SESSION_ACT_CHECK_ACCOUNT, "确认");
    session_logic_check_result(&s, true, true, "n", 1);
    CHECK(!session_logic_refresh(&s), "落盘前: 不接受刷新");
    take(&s, SESSION_ACT_SAVE_COOKIE, "落盘");
    session_logic_save_result(&s, true);
    CHECK(!session_logic_refresh(&s), "已登录: 不接受刷新");

    /* 退出登录 */
    session_logic_forget(&s);
    CHECK(s.state == SESSION_ST_GETTING_QR && s.next == SESSION_ACT_FETCH_QR && !s.busy,
          "退出登录(联网): 回到取码");
    CHECK(s.nickname[0] == 0 && s.uid == 0, "退出登录: 昵称清空");
    CHECK(!s.has_cookie, "退出登录: 登录态记为没有(否则重新联网会去确认一个不存在的登录态)");
    session_logic_net(&s, false);
    session_logic_forget(&s);
    CHECK(s.state == SESSION_ST_OFFLINE, "退出登录(离线): 离线");
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "之后联网: 取码");

    /* 计时 */
    session_logic_init(&s, false);
    session_logic_net(&s, true);
    take(&s, SESSION_ACT_FETCH_QR, "取码");
    session_logic_key_result(&s, false);
    session_logic_tick(&s, 0xFFFFFFFFu);
    CHECK(s.wait_ms == 0, "一下子走很多: 钳到 0");
    session_logic_tick(&s, 1000);
    CHECK(s.wait_ms == 0, "已经是 0: 还是 0");
    take(&s, SESSION_ACT_FETCH_QR, "取码");
    session_logic_key_result(&s, true);
    session_logic_tick(&s, 2000);
    CHECK(s.wait_ms == 0, "恰好走完");
}

/* ==================== 文案与短词 ==================== */
static void test_text(void)
{
    session_logic_t s;
    char buf[48];
    session_logic_init(&s, true);
    session_logic_net(&s, true);
    const session_state_t order[] = {
        SESSION_ST_OFFLINE, SESSION_ST_CHECKING, SESSION_ST_LOGGED_IN, SESSION_ST_GETTING_QR,
        SESSION_ST_WAIT_SCAN, SESSION_ST_SCANNED, SESSION_ST_EXPIRED, SESSION_ST_CONFIRMING,
        SESSION_ST_ERROR, SESSION_ST_BLOCKED, SESSION_ST_COOKIE_BAD,
    };
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        s.state = order[i];
        s.next = SESSION_ACT_NONE;
        session_state_text(&s, buf, sizeof(buf));
        CHECK(buf[0] != 0 && strlen(buf) < sizeof(buf), "每个状态都有文案且放得下 48 字节");
        CHECK(session_state_word(order[i]) != NULL && session_state_word(order[i])[0] != 0,
              "每个状态都有短词");
    }
    s.state = SESSION_ST_ERROR;
    s.next = SESSION_ACT_CHECK_ACCOUNT;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "网络出错, 正在重试…") == 0, "出错重试中的文案");
    s.next = SESSION_ACT_NONE;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "连接失败") == 0, "出错到头的文案");
    s.state = SESSION_ST_SCANNED;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "已扫码, 请在手机上确认") == 0, "已扫码的文案");
    s.state = SESSION_ST_WAIT_SCAN;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "等待扫码…") == 0, "等扫码的文案");
    s.state = SESSION_ST_EXPIRED;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strcmp(buf, "二维码已过期") == 0, "过期的文案");

    /* 屏幕一行放得下: 圆形屏在这一行的宽度约 340 像素, 18px 字号的汉字最多 18 个 */
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        s.state = order[i];
        s.next = SESSION_ACT_NONE;
        session_state_text(&s, buf, sizeof(buf));
        size_t chars = 0;
        for (const char *p = buf; *p; p++) {
            if (((unsigned char)*p & 0xC0) != 0x80) chars++;
        }
        CHECK(chars <= 18, "文案不超过 18 个字符(屏幕一行)");
    }
    s.state = SESSION_ST_ERROR;
    s.next = SESSION_ACT_CHECK_ACCOUNT;
    session_state_text(&s, buf, sizeof(buf));
    CHECK(strlen(buf) == strlen("网络出错, 正在重试…"), "出错重试中的文案也放得下");

    char tiny[4];
    session_state_text(&s, tiny, sizeof(tiny));
    CHECK(strlen(tiny) < sizeof(tiny), "容量很小: 不越界");
    session_state_text(&s, buf, 0);
    CHECK(true, "容量为 0: 不崩");
    CHECK(strcmp(session_state_word((session_state_t)99), "?") == 0, "未知状态的短词");
    CHECK(strcmp(session_state_word(SESSION_ST_LOGGED_IN), "logged_in") == 0, "已登录的短词");
}

static void test_check_steps(void)
{
    /* 请求成功却没登录: 往下走; 四步做完就停 */
    CHECK(session_logic_check_next(SESSION_STEP_ACCOUNT_PLAIN, true, false) == SESSION_STEP_REFRESH_PLAIN,
          "① 成功没登录 → ②");
    CHECK(session_logic_check_next(SESSION_STEP_REFRESH_PLAIN, true, false) == SESSION_STEP_REFRESH_WEAPI,
          "② 成功没登录 → ③");
    CHECK(session_logic_check_next(SESSION_STEP_REFRESH_WEAPI, true, false) == SESSION_STEP_ACCOUNT_WEAPI,
          "③ 成功没登录 → ④");
    CHECK(session_logic_check_next(SESSION_STEP_ACCOUNT_WEAPI, true, false) == SESSION_STEP_DONE,
          "④ 成功没登录 → 停(四步做完)");
    /* 已经登录: 停, 不再往下 */
    CHECK(session_logic_check_next(SESSION_STEP_ACCOUNT_PLAIN, true, true) == SESSION_STEP_DONE, "① 就登录了: 停");
    CHECK(session_logic_check_next(SESSION_STEP_REFRESH_PLAIN, true, true) == SESSION_STEP_DONE, "② 登录了: 停");
    CHECK(session_logic_check_next(SESSION_STEP_ACCOUNT_WEAPI, true, true) == SESSION_STEP_DONE, "④ 登录了: 停");
    /* 请求失败: 停(交给自动重试, 不再往下试别的发法) */
    CHECK(session_logic_check_next(SESSION_STEP_ACCOUNT_PLAIN, false, false) == SESSION_STEP_DONE, "① 请求失败: 停");
    CHECK(session_logic_check_next(SESSION_STEP_REFRESH_WEAPI, false, false) == SESSION_STEP_DONE, "③ 请求失败: 停");
    CHECK(session_logic_check_next(SESSION_STEP_REFRESH_PLAIN, false, true) == SESSION_STEP_DONE,
          "请求失败时即使看着像登录了也不算: 停");
    /* 越界的步号 */
    CHECK(session_logic_check_next(0, true, false) == SESSION_STEP_DONE && session_logic_check_next(9, true, false) == SESSION_STEP_DONE,
          "步号不对: 停");

    /* 整条路: 板上实测过的那种(① 就登录)只走一步; 最坏的情况四步都走 */
    int steps = 1;
    int next = session_logic_check_next(1, true, false);
    while (next != SESSION_STEP_DONE) {
        steps++;
        next = session_logic_check_next(next, true, false);
    }
    CHECK(steps == 4, "一路没登录: 正好四步");
    CHECK(session_logic_check_next(1, true, true) == SESSION_STEP_DONE, "① 就登录: 只走一步");
}

int main(void)
{
    int n = 0;
    printf("test_session_logic:\n");
    printf("  完整扫码登录主线\n");   test_full_login();               n++;
    printf("  开机带着登录态\n");     test_boot_with_cookie();         n++;
    printf("  过期\n");               test_expired();                  n++;
    printf("  自动重试\n");           test_retry_backoff();            n++;
    printf("  查码重试\n");           test_poll_retry_keeps_scanned(); n++;
    printf("  cookie 相关出错后的刷新\n"); test_refresh_after_cookie_errors(); n++;
    printf("  扫码成功但 cookie 不算登录\n"); test_authed_but_invalid(); n++;
    printf("  被风控拒绝\n");         test_blocked();                  n++;
    printf("  掉线\n");               test_offline();                  n++;
    printf("  杂项\n");               test_misc();                     n++;
    printf("  文案与短词\n");         test_text();                     n++;
    printf("  新 cookie 罐的四步确认\n"); test_check_steps();          n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
