/*
 * test_prov_logic.c —— 网页配网判定逻辑回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_prov_web -o /tmp/test_prov_logic \
 *       firmware/components/app_prov_web/test/test_prov_logic.c \
 *       firmware/components/app_prov_web/prov_logic.c \
 *   && /tmp/test_prov_logic
 *
 * 覆盖: 窗口状态机(等手机↔手机已连、提交、成功/失败、试连中不接受外部变化、失败后手机离开)、
 * 试连超时(边界、计时饱和、非试连状态不累计)、提交内容校验(热点名长度与首尾空白、加密方式、
 * 密码长度含 64 位十六进制特例)、原因码/校验/状态文案、信号格分档、热点名 UTF-8 净化
 * (ASCII、合法中文与 emoji、非法字节、截断序列、过长编码、代理区、控制字符、容量不足)。
 */
#include <stdio.h>
#include <string.h>

#include "prov_logic.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)
#define CHECK_STR(a, b, msg) do { \
    if (strcmp((a), (b)) != 0) { \
        printf("  FAIL %s:%d %s: got \"%s\" want \"%s\"\n", __FILE__, __LINE__, msg, (a), (b)); \
        s_fail++; \
    } \
} while (0)

/* ==================== 状态机 ==================== */
static void test_open_close(void)
{
    prov_logic_t l;
    prov_logic_init(&l);
    CHECK(l.state == PROV_ST_STOPPED && prov_logic_is_final(&l) == false, "初始: 已关闭, 未出结果");
    CHECK(prov_logic_can_submit(&l) == false, "初始: 不能提交");
    prov_logic_submit(&l);
    CHECK(l.state == PROV_ST_STOPPED, "未开窗时提交无效");

    prov_logic_open(&l);
    CHECK(l.state == PROV_ST_WAIT_PHONE && l.phone_cnt == 0, "开窗 → 等手机");
    CHECK(prov_logic_can_submit(&l) == true, "等手机: 可以提交");

    prov_logic_close(&l);
    CHECK(l.state == PROV_ST_STOPPED, "关窗 → 已关闭");
}

static void test_phone_comes_goes(void)
{
    prov_logic_t l;
    prov_logic_open(&l);
    prov_logic_phone(&l, true);
    CHECK(l.state == PROV_ST_PHONE_CONNECTED && l.phone_cnt == 1, "手机连上热点");
    prov_logic_phone(&l, true);
    CHECK(l.phone_cnt == 2, "第二台手机");
    prov_logic_phone(&l, false);
    CHECK(l.state == PROV_ST_PHONE_CONNECTED && l.phone_cnt == 1, "走一台还剩一台");
    prov_logic_phone(&l, false);
    CHECK(l.state == PROV_ST_WAIT_PHONE && l.phone_cnt == 0, "全走了 → 回到等手机");
    prov_logic_phone(&l, false);
    CHECK(l.phone_cnt == 0, "没人时再走, 计数不变成负数");

    /* 计数有上限, 不会溢出成负数 */
    for (int i = 0; i < 150; i++) prov_logic_phone(&l, true);
    CHECK(l.phone_cnt == 100 && l.phone_cnt > 0, "连上 150 台: 计数钳在 100, 仍是正数");
    for (int i = 0; i < 150; i++) prov_logic_phone(&l, false);
    CHECK(l.phone_cnt == 0 && l.state == PROV_ST_WAIT_PHONE, "全走了: 回到 0 与等手机");

    /* 等手机/手机已连两个状态下, 外来的掉线通知不改变状态 */
    CHECK(prov_logic_result_disconnected(&l, 201) == false, "等手机时的掉线通知: 不是试连结果");
    CHECK(l.state == PROV_ST_WAIT_PHONE, "等手机时的掉线通知: 状态不变");
    CHECK(prov_logic_result_ip(&l) == false, "等手机时的 IP 通知: 不是试连结果");
}

static void test_success_path(void)
{
    prov_logic_t l;
    prov_logic_open(&l);
    prov_logic_phone(&l, true);
    prov_logic_submit(&l);
    CHECK(l.state == PROV_ST_CONNECTING && l.ever_tried == true, "提交 → 试连中");
    CHECK(prov_logic_can_submit(&l) == false, "试连中: 不能再提交");
    prov_logic_submit(&l);
    CHECK(l.state == PROV_ST_CONNECTING, "试连中的重复提交被忽略");

    /* 试连中手机离开: 试连照常进行 */
    prov_logic_phone(&l, false);
    CHECK(l.state == PROV_ST_CONNECTING, "试连中手机离开: 仍是试连中");
    /* 试连中来了掉线通知之前先来 IP: 成功 */
    CHECK(prov_logic_result_ip(&l) == true, "拿到 IP → 成功");
    CHECK(l.state == PROV_ST_SUCCESS && prov_logic_is_final(&l) == true, "成功是终态");
    CHECK(prov_logic_can_submit(&l) == false, "成功后: 不能提交");
    CHECK(prov_logic_result_disconnected(&l, 200) == false, "成功后的掉线通知被忽略");
    CHECK(l.state == PROV_ST_SUCCESS, "成功后的掉线通知: 状态不变");
}

static void test_fail_then_retry(void)
{
    prov_logic_t l;
    prov_logic_open(&l);
    prov_logic_submit(&l);                  /* 没有手机也能提交(比如调试) */
    CHECK(l.state == PROV_ST_CONNECTING, "等手机状态提交 → 试连中");
    CHECK(prov_logic_result_disconnected(&l, 202) == true, "掉线 → 失败");
    CHECK(l.state == PROV_ST_FAILED && prov_logic_is_final(&l) == true, "失败是终态");
    CHECK(l.fail_reason == 202 && l.fail_timeout == false, "记下原因码, 不是超时");
    CHECK(prov_logic_can_submit(&l) == true, "失败后可以重试");

    prov_logic_submit(&l);
    CHECK(l.state == PROV_ST_CONNECTING && l.fail_reason == 202, "重试 → 试连中(原因码保留到下次结果)");
    CHECK(prov_logic_result_ip(&l) == true && l.state == PROV_ST_SUCCESS, "重试成功");

    /* 失败后手机离开 → 回到等手机 */
    prov_logic_open(&l);
    prov_logic_phone(&l, true);
    prov_logic_submit(&l);
    prov_logic_result_disconnected(&l, 201);
    CHECK(l.state == PROV_ST_FAILED, "试连失败");
    prov_logic_phone(&l, false);
    CHECK(l.state == PROV_ST_WAIT_PHONE, "失败后手机离开 → 等手机");

    /* 失败后手机还在 → 保持失败(等用户在手机上重试) */
    prov_logic_open(&l);
    prov_logic_phone(&l, true);
    prov_logic_submit(&l);
    prov_logic_result_disconnected(&l, 201);
    prov_logic_phone(&l, true);
    CHECK(l.state == PROV_ST_FAILED, "失败后手机还在: 保持失败");
}

static void test_timeout(void)
{
    prov_logic_t l;
    prov_logic_open(&l);
    prov_logic_submit(&l);
    CHECK(prov_logic_tick(&l, 100, 1000) == false, "tick 没触发超时时返回 false");
    prov_logic_tick(&l, 800, 1000);
    CHECK(l.state == PROV_ST_CONNECTING, "900ms: 未到 1000ms 超时");
    prov_logic_tick(&l, 99, 1000);
    CHECK(l.state == PROV_ST_CONNECTING, "999ms: 未到超时");
    CHECK(prov_logic_tick(&l, 1, 1000) == true, "触发超时失败的那次 tick 返回 true(调用方据此让驱动放弃)");
    CHECK(l.state == PROV_ST_FAILED && l.fail_timeout == true && l.fail_reason == 0,
          "1000ms: 恰好到超时 → 失败(超时, 无原因码)");
    CHECK(prov_logic_is_final(&l) == true, "超时失败是终态");
    /* 超时之后才到的结果被忽略 */
    CHECK(prov_logic_result_ip(&l) == false, "超时后的 IP: 不是试连结果");
    CHECK(prov_logic_result_disconnected(&l, 201) == false, "超时后的掉线: 不是试连结果");

    /* 计时相加溢出时饱和到最大值, 不能回绕成小数(回绕会让超时永远不触发) */
    prov_logic_open(&l);
    prov_logic_submit(&l);
    prov_logic_tick(&l, 0x80000000u, 0xFFFFFFFFu);
    CHECK(l.state == PROV_ST_CONNECTING && l.elapsed_ms == 0x80000000u, "半程: 未超时");
    prov_logic_tick(&l, 0x80000000u, 0xFFFFFFFFu);        /* 0x80000000 + 0x80000000 溢出 */
    CHECK(l.state == PROV_ST_FAILED && l.fail_timeout == true,
          "相加溢出: 饱和到最大值 → 超时(而不是回绕成 0 永不超时)");
    /* 差一点点溢出的情形 */
    prov_logic_open(&l);
    prov_logic_submit(&l);
    prov_logic_tick(&l, 0xFFFFFFF0u, 0xFFFFFFFFu);
    CHECK(l.state == PROV_ST_CONNECTING && l.elapsed_ms == 0xFFFFFFF0u, "接近最大值: 未超时");
    prov_logic_tick(&l, 0x20u, 0xFFFFFFFFu);              /* 0xFFFFFFF0 + 0x20 溢出 */
    CHECK(l.state == PROV_ST_FAILED && l.fail_timeout == true, "接近最大值再溢出: 超时");
    /* 回绕的真危害: 多次正常累加必须能跨过阈值 */
    prov_logic_open(&l);
    prov_logic_submit(&l);
    for (int i = 0; i < 3; i++) prov_logic_tick(&l, 400, 1000);
    CHECK(l.state == PROV_ST_FAILED && l.fail_timeout == true, "3×400ms 跨过 1000ms: 超时");

    /* 非试连状态不累计, 且把残留的计时清掉(防御: 正常流程到不了这种状态, 直接构造) */
    prov_logic_open(&l);
    prov_logic_tick(&l, 5000, 1000);
    CHECK(l.state == PROV_ST_WAIT_PHONE && l.elapsed_ms == 0, "等手机时 tick: 不累计不超时");
    prov_logic_submit(&l);
    prov_logic_tick(&l, 500, 60000);
    CHECK(l.state == PROV_ST_CONNECTING && l.elapsed_ms == 500, "试连中累计到 500");
    l.state = PROV_ST_WAIT_PHONE;                       /* 直接改成非试连状态, 计时还留着 */
    prov_logic_tick(&l, 10, 60000);
    CHECK(l.state == PROV_ST_WAIT_PHONE && l.elapsed_ms == 0, "非试连状态的 tick 清掉残留计时");
    /* 超时为 0: 立即超时 */
    prov_logic_submit(&l);
    CHECK(prov_logic_tick(&l, 0, 0) == true, "超时 0ms: 首个 tick 即超时(返回 true)");
    CHECK(l.state == PROV_ST_FAILED && l.fail_timeout == true, "超时 0ms: 首个 tick 即超时");
}

/* ==================== 校验 ==================== */
static void test_check_ssid(void)
{
    char buf[64];
    CHECK(prov_check_ssid(NULL) == PROV_CHK_NO_AP, "空指针 = 没选热点");
    CHECK(prov_check_ssid("") == PROV_CHK_NO_AP, "空串 = 没选热点");
    CHECK(prov_check_ssid("a") == PROV_OK, "1 字节 OK");
    memset(buf, 'a', 33);
    buf[32] = 0;
    CHECK(prov_check_ssid(buf) == PROV_OK, "32 字节 OK");
    buf[32] = 'a';
    buf[33] = 0;
    CHECK(prov_check_ssid(buf) == PROV_CHK_BAD_SSID, "33 字节太长");
    CHECK(prov_check_ssid(" abc") == PROV_CHK_BAD_SSID, "开头空格");
    CHECK(prov_check_ssid("abc ") == PROV_CHK_BAD_SSID, "结尾空格");
    CHECK(prov_check_ssid("a b") == PROV_OK, "中间空格可以");
    CHECK(prov_check_ssid("中文") == PROV_OK, "中文(6 字节) OK");
}

static void test_check_sec_pass(void)
{
    char buf[80];
    CHECK(prov_check_sec(PROV_SEC_OPEN) == PROV_OK, "开放网络支持");
    CHECK(prov_check_sec(PROV_SEC_PSK) == PROV_OK, "个人版支持");
    CHECK(prov_check_sec(PROV_SEC_UNKNOWN) == PROV_OK, "未知加密方式放行(按密码推)");
    CHECK(prov_check_sec(PROV_SEC_UNSUPPORTED) == PROV_CHK_SEC_UNSUPPORTED, "WEP/企业版不支持");

    CHECK(prov_check_pass(PROV_SEC_OPEN, "") == PROV_OK, "开放网络: 空密码 OK");
    CHECK(prov_check_pass(PROV_SEC_OPEN, NULL) == PROV_OK, "开放网络: 没有密码字段 OK");
    CHECK(prov_check_pass(PROV_SEC_OPEN, "12345678") == PROV_CHK_PASS_NOT_NEEDED, "开放网络: 填了密码");
    CHECK(prov_check_pass(PROV_SEC_PSK, "") == PROV_CHK_PASS_REQUIRED, "个人版: 空密码");
    CHECK(prov_check_pass(PROV_SEC_PSK, NULL) == PROV_CHK_PASS_REQUIRED, "个人版: 没有密码字段");
    CHECK(prov_check_pass(PROV_SEC_PSK, "1234567") == PROV_CHK_PASS_TOO_SHORT, "7 位太短");
    CHECK(prov_check_pass(PROV_SEC_PSK, "12345678") == PROV_OK, "8 位 OK");
    memset(buf, 'x', 63);
    buf[63] = 0;
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_OK, "63 位 OK");
    buf[63] = 'x';
    buf[64] = 0;
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_CHK_PASS_TOO_LONG, "64 位非十六进制太长");
    for (int i = 0; i < 64; i++) buf[i] = "0123456789abcdef"[i % 16];
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_OK, "64 位十六进制 OK");
    for (int i = 0; i < 64; i++) buf[i] = "0123456789ABCDEF"[i % 16];
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_OK, "64 位大写十六进制 OK");
    buf[40] = 'g';
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_CHK_PASS_TOO_LONG, "64 位里有一个非十六进制");
    buf[40] = '0';
    buf[64] = '0';
    buf[65] = 0;
    CHECK(prov_check_pass(PROV_SEC_PSK, buf) == PROV_CHK_PASS_TOO_LONG, "65 位太长");
    CHECK(prov_check_pass(PROV_SEC_UNKNOWN, "") == PROV_CHK_PASS_REQUIRED, "未知加密方式按个人版处理");
}

/* ==================== 文案 ==================== */
static void test_texts(void)
{
    char buf[96];
    CHECK_STR(prov_fail_text(201, false, buf, sizeof(buf)), "找不到这个 WiFi, 请靠近路由器后重新扫描", "201");
    CHECK_STR(prov_fail_text(202, false, buf, sizeof(buf)), "WiFi 密码错误", "202");
    CHECK_STR(prov_fail_text(15, false, buf, sizeof(buf)), "WiFi 密码错误, 或路由器拒绝了连接", "15");
    CHECK_STR(prov_fail_text(0, true, buf, sizeof(buf)), "连接超时, 没有收到路由器的答复", "超时优先于原因码");
    CHECK_STR(prov_fail_text(201, true, buf, sizeof(buf)), "连接超时, 没有收到路由器的答复", "超时优先(带原因码)");
    CHECK(strstr(prov_fail_text(999, false, buf, sizeof(buf)), "999") != NULL, "未知原因码带上代码");
    CHECK_STR(prov_fail_text(0, false, buf, sizeof(buf)), "连接失败(代码 0)", "原因码 0 且非超时");
    /* 小缓冲: 不越界、NUL 结尾 */
    char small[8];
    prov_fail_text(201, false, small, sizeof(small));
    CHECK(small[sizeof(small) - 1] == 0, "小缓冲: 末尾 NUL");

    for (int c = 0; c <= (int)PROV_CHK_PASS_NOT_NEEDED; c++) {
        const char *t = prov_check_text((prov_check_t)c);
        CHECK(t != NULL && strlen(t) < 64, "校验文案非空且不超长");
    }
    CHECK_STR(prov_check_text(PROV_OK), "", "OK 没有文案");
    CHECK(strlen(prov_check_text(PROV_CHK_PASS_TOO_SHORT)) > 0, "错误有文案");
    CHECK(strlen(prov_check_text((prov_check_t)99)) > 0, "未知结果码也有文案");

    CHECK(strlen(prov_state_text(PROV_ST_WAIT_PHONE)) > 0, "等手机有文案");
    CHECK(strlen(prov_state_text(PROV_ST_PHONE_CONNECTED)) > 0, "手机已连有文案");
    CHECK(strlen(prov_state_text(PROV_ST_CONNECTING)) > 0, "试连中有文案");
    CHECK(strlen(prov_state_text(PROV_ST_FAILED)) > 0, "失败有文案");
    CHECK(strlen(prov_state_text(PROV_ST_SUCCESS)) > 0, "成功有文案");
    CHECK_STR(prov_state_text(PROV_ST_STOPPED), "", "已关闭没有文案");

    /* 屏幕用的短版原因: 与长版同一组原因码, 但每个都不超过 9 个汉字(27 字节) */
    struct { int reason; bool timeout; const char *want; } shorts[] = {
        { 201, false, "找不到这个 WiFi" },
        { 210, false, "加密方式不支持" },
        { 202, false, "WiFi 密码错误" },
        { 15,  false, "密码错误或被拒绝" },
        { 203, false, "路由器拒绝连接" },
        { 200, false, "信号太弱" },
        { 5,   false, "路由器设备已满" },
        { 0,   true,  "连接超时" },
    };
    for (size_t i = 0; i < sizeof(shorts) / sizeof(shorts[0]); i++) {
        prov_fail_short(shorts[i].reason, shorts[i].timeout, buf, sizeof(buf));
        CHECK_STR(buf, shorts[i].want, "短版原因文案");
        CHECK(strlen(buf) <= 27, "短版原因不超过 9 个汉字");
    }
    CHECK_STR(prov_fail_short(777, false, buf, sizeof(buf)), "连接失败(777)", "未知原因码的短版");
    CHECK(strlen(prov_fail_short(2147483647, false, buf, sizeof(buf))) <= 27, "最大原因码的短版也不超长");
    /* 每个长版有对应原因码的, 短版都要有(不能长版说得出、短版落成"连接失败") */
    const int known[] = { 201, 210, 202, 2, 3, 15, 204, 14, 203, 205, 200, 4, 5 };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        prov_fail_short(known[i], false, buf, sizeof(buf));
        CHECK(strncmp(buf, "连接失败", 12) != 0, "已知原因码在短版里也有专门文案");
    }

    /* 扫描结果里的加密方式数值 → 类别 */
    CHECK(prov_sec_from_auth(0) == PROV_SEC_OPEN, "开放网络");
    CHECK(prov_sec_from_auth(2) == PROV_SEC_PSK && prov_sec_from_auth(3) == PROV_SEC_PSK &&
          prov_sec_from_auth(4) == PROV_SEC_PSK && prov_sec_from_auth(6) == PROV_SEC_PSK &&
          prov_sec_from_auth(7) == PROV_SEC_PSK && prov_sec_from_auth(8) == PROV_SEC_PSK,
          "WPA / WPA2 / WPA3 个人版、WAPI: 个人版");
    CHECK(prov_sec_from_auth(1) == PROV_SEC_UNSUPPORTED, "WEP: 不支持");
    CHECK(prov_sec_from_auth(5) == PROV_SEC_UNSUPPORTED, "企业版: 不支持");
    CHECK(prov_sec_from_auth(9) == PROV_SEC_UNSUPPORTED && prov_sec_from_auth(200) == PROV_SEC_UNSUPPORTED,
          "OWE 和不认识的数值: 不支持");

    CHECK_STR(prov_state_word(PROV_ST_WAIT_PHONE), "wait", "wait");
    CHECK_STR(prov_state_word(PROV_ST_PHONE_CONNECTED), "phone", "phone");
    CHECK_STR(prov_state_word(PROV_ST_CONNECTING), "connecting", "connecting");
    CHECK_STR(prov_state_word(PROV_ST_FAILED), "failed", "failed");
    CHECK_STR(prov_state_word(PROV_ST_SUCCESS), "success", "success");
    CHECK_STR(prov_state_word(PROV_ST_STOPPED), "stopped", "stopped");

    CHECK(prov_rssi_bars(0) == 3 && prov_rssi_bars(-55) == 3, "信号格: 很强");
    CHECK(prov_rssi_bars(-56) == 2 && prov_rssi_bars(-67) == 2, "信号格: 较强");
    CHECK(prov_rssi_bars(-68) == 1 && prov_rssi_bars(-78) == 1, "信号格: 一般");
    CHECK(prov_rssi_bars(-79) == 0 && prov_rssi_bars(-127) == 0, "信号格: 较弱");
}

/* ==================== UTF-8 净化 ==================== */
static void test_sanitize(void)
{
    char dst[160];
    const char fffd[] = "\xEF\xBF\xBD";

    prov_sanitize_utf8("abc 123", 7, dst, sizeof(dst));
    CHECK_STR(dst, "abc 123", "ASCII 原样");

    prov_sanitize_utf8("\xE4\xB8\xAD\xF0\x9F\x98\x80", 7, dst, sizeof(dst));
    CHECK_STR(dst, "\xE4\xB8\xAD\xF0\x9F\x98\x80", "合法中文与 emoji 保留");

    prov_sanitize_utf8("a\xFF" "b", 3, dst, sizeof(dst));
    {
        char want[16];
        snprintf(want, sizeof(want), "a%sb", fffd);
        CHECK_STR(dst, want, "非法字节 → U+FFFD");
    }

    prov_sanitize_utf8("\xE4\xB8", 2, dst, sizeof(dst));
    {
        char want[16];
        snprintf(want, sizeof(want), "%s%s", fffd, fffd);
        CHECK_STR(dst, want, "截断的 3 字节序列 → 两个 U+FFFD");
    }

    prov_sanitize_utf8("\xC0\x80", 2, dst, sizeof(dst));
    {
        char want[16];
        snprintf(want, sizeof(want), "%s%s", fffd, fffd);
        CHECK_STR(dst, want, "过长编码 → 两个 U+FFFD");
    }

    prov_sanitize_utf8("\xED\xA0\x80", 3, dst, sizeof(dst));
    {
        char want[24];
        snprintf(want, sizeof(want), "%s%s%s", fffd, fffd, fffd);
        CHECK_STR(dst, want, "代理区 → 三个 U+FFFD");
    }

    prov_sanitize_utf8("a\x01" "b" "\x7F", 4, dst, sizeof(dst));
    CHECK_STR(dst, "a?b?", "控制字符 → ?");

    prov_sanitize_utf8("\x80", 1, dst, sizeof(dst));
    CHECK_STR(dst, fffd, "续字节打头 → U+FFFD");

    /* 热点名不要求 NUL 结尾: 32 字节的 GBK 名字, 全部被换成 U+FFFD(每字节 3 字节 = 96) */
    {
        char raw[32];
        memset(raw, 0xD6, sizeof(raw));      /* 0xD6 是合法 2 字节序列的首字节, 但后面全是 D6 */
        prov_sanitize_utf8(raw, sizeof(raw), dst, sizeof(dst));
        CHECK(strlen(dst) == 32 * 3, "32 个孤立首字节 → 96 字节的 U+FFFD");
    }

    /* 容量不足: 截断, 不越界, NUL 结尾(ASan 负责越界) */
    char small[5];
    prov_sanitize_utf8("abcdef", 6, small, sizeof(small));
    CHECK_STR(small, "abcd", "容量 5 只放得下 4 个 ASCII");
    prov_sanitize_utf8("\xFF\xFF\xFF\xFF", 4, small, sizeof(small));
    CHECK_STR(small, fffd, "容量 5 只放得下一个 U+FFFD");
    prov_sanitize_utf8(NULL, 0, dst, sizeof(dst));
    CHECK_STR(dst, "", "空指针 → 空串");
    prov_sanitize_utf8("abc", 0, dst, sizeof(dst));
    CHECK_STR(dst, "", "长度 0 → 空串");
}

int main(void)
{
    test_open_close();
    test_phone_comes_goes();
    test_success_path();
    test_fail_then_retry();
    test_timeout();
    test_check_ssid();
    test_check_sec_pass();
    test_texts();
    test_sanitize();
    if (s_fail == 0) {
        printf("test_prov_logic: PASS\n");
        return 0;
    }
    printf("test_prov_logic: %d FAIL\n", s_fail);
    return 1;
}
