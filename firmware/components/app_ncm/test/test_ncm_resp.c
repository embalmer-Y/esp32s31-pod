/*
 * test_ncm_resp.c —— 网易云接口响应解析回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_ncm/include \
 *       -I firmware/managed_components/espressif__cjson/cJSON -o /tmp/test_ncm_resp \
 *       firmware/components/app_ncm/test/test_ncm_resp.c \
 *       firmware/components/app_ncm/ncm_resp.c \
 *       firmware/managed_components/espressif__cjson/cJSON/cJSON.c \
 *   && /tmp/test_ncm_resp
 *
 * 用真的 cJSON(托管组件的源文件), 不写桩 —— 解析行为(字符串型 code、null、坏 JSON)要和
 * 板上一致。响应样例取自 2026-11-28 电脑匿名直连的实测形态; 803 成功与已登录账号的样例是
 * 按社区文档构造的,【待上板验证】(见 ncm_resp.h 文件头)。
 *
 * 覆盖: unikey(成功、code 不是 200、缺字段、类型不对、过长、含空白/控制字符/非 ASCII、
 * 坏 JSON、字符串型 code、恰好放得下、空串); 扫码状态(四个返回码、其他码回传原码、非 JSON、
 * 只在 803 时取 cookie; cookie 罐: 多条全收并去掉属性、登录态相关的优先、同名覆盖、每条只认
 * 第一对、NULL 与空白、控制字符 / 空白 / 分号拒收、名字不合格不收、放不下整条不收而不截断、
 * 往罐里加与名字一览); 风控返回码(8821 / -462 / 8810 单独一类、不取 cookie;
 * 说明文字 / 验证地址 / 验证类型的提取, 控制字符与截断); 账号信息(已登录取昵称与 uid、
 * userId 缺失时取 account.id、未登录的实测形态、301、昵称缺失、昵称按字符边界截断、坏 JSON)。
 * M3: 歌单列表(specialType 5 → 名字像 → 第一个; 字符串型字段; 坏情形)、歌单详情的全部歌曲 id(没有 id 的
 * 条目跳过、放不下、trackCount)、歌曲详情(songs + privileges 按 id 对应、可播性、老形态 artists、超长截断、
 * skipped)、播放地址(剥离 query、播不了 / 试听 / 空串 / 响应 code 301 / 地址太长)、JSON 形态描述(不含值)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ncm_resp.h"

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

/* ==================== unikey ==================== */
static void test_unikey(void)
{
    char key[NCM_UNIKEY_MAX];

    memset(key, 'x', sizeof(key));
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"abc-123_xyz\"}", key, sizeof(key)) == 0,
          "成功: 返回 0");
    CHECK_STR(key, "abc-123_xyz", "成功: 取到 key");

    CHECK(ncm_resp_unikey("{\"code\":301,\"unikey\":\"abc\"}", key, sizeof(key)) == -1,
          "code 不是 200: 失败");
    CHECK(key[0] == 0, "失败: 输出清空");
    CHECK(ncm_resp_unikey("{\"code\":200}", key, sizeof(key)) == -1, "缺 unikey: 失败");
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":12345}", key, sizeof(key)) == -1,
          "unikey 不是字符串: 失败");
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"\"}", key, sizeof(key)) == -1,
          "unikey 是空串: 失败");
    CHECK(ncm_resp_unikey("{\"unikey\":\"abc\"}", key, sizeof(key)) == -1, "缺 code: 失败");
    CHECK(ncm_resp_unikey("not json", key, sizeof(key)) == -1, "坏 JSON: 失败");
    CHECK(ncm_resp_unikey(NULL, key, sizeof(key)) == -1, "NULL: 失败");
    CHECK(ncm_resp_unikey("[]", key, sizeof(key)) == -1, "顶层是数组: 失败");
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"abc\"}", NULL, 16) == -1,
          "输出指针为空: 失败");
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"abc\"}", key, 0) == -1,
          "容量为 0: 失败");

    /* 字符串型 code 也认 */
    CHECK(ncm_resp_unikey("{\"code\":\"200\",\"unikey\":\"abc\"}", key, sizeof(key)) == 0,
          "字符串型 code 200: 成功");
    CHECK_STR(key, "abc", "字符串型 code: 取到 key");
    CHECK(ncm_resp_unikey("{\"code\":\"200x\",\"unikey\":\"abc\"}", key, sizeof(key)) == -1,
          "code 是 200 后面拖了字符: 失败(不能只看前缀)");
    CHECK(ncm_resp_unikey("{\"code\":\"99999999999\",\"unikey\":\"abc\"}", key, sizeof(key)) == -1,
          "code 是越界的数字串: 失败");

    /* 容量边界: key 10 字符 → 容量 11 恰好放得下, 10 放不下 */
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"0123456789\"}", key, 11) == 0,
          "恰好放得下: 成功");
    CHECK_STR(key, "0123456789", "恰好放得下: 完整");
    memset(key, 'y', sizeof(key));
    CHECK(ncm_resp_unikey("{\"code\":200,\"unikey\":\"0123456789\"}", key, 10) == -1,
          "放不下: 失败");
    CHECK(key[0] == 0, "放不下: 输出清空, 不留半截");

    /* key 要原样拼进二维码地址: 空白、控制字符、非 ASCII 一律不收 */
    const char *bad[] = {
        "{\"code\":200,\"unikey\":\"ab cd\"}", "{\"code\":200,\"unikey\":\"ab\\tcd\"}",
        "{\"code\":200,\"unikey\":\"ab\\ncd\"}", "{\"code\":200,\"unikey\":\"ab\\u0001cd\"}",
        "{\"code\":200,\"unikey\":\"ab\\u007fcd\"}", "{\"code\":200,\"unikey\":\"中文\"}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(ncm_resp_unikey(bad[i], key, sizeof(key)) == -1, "key 含非法字符: 失败");
        CHECK(key[0] == 0, "key 含非法字符: 输出清空");
    }
    /* 实测形态: 36 字符 */
    CHECK(ncm_resp_unikey(
              "{\"code\":200,\"unikey\":\"a1b2c3d4-5e6f-7890-abcd-ef1234567890\"}", key,
              sizeof(key)) == 0, "实测形态 36 字符: 成功");
    CHECK_STR(key, "a1b2c3d4-5e6f-7890-abcd-ef1234567890", "实测形态: 完整");
}

/* ==================== 扫码状态 ==================== */
static void test_poll_codes(void)
{
    char ck[NCM_COOKIE_MAX];
    int code = -1;

    /* 只有 803 才碰 cookie: 别的返回码即使响应带了 MUSIC_U 也不取 */
    const char *with_mu[] = { "MUSIC_U=shouldnot; Path=/" };
    memset(ck, 'z', sizeof(ck));
    CHECK(ncm_resp_qr_poll("{\"code\":801,\"message\":\"等待扫码\"}", with_mu, 1, ck,
                           sizeof(ck), &code) == NCM_QR_WAIT_SCAN, "801: 等待扫码");
    CHECK(code == 801, "801: 回传原码");
    CHECK(ck[0] == 0, "801: 不取 cookie");

    CHECK(ncm_resp_qr_poll("{\"code\":802,\"message\":\"待确认\"}", NULL, 0, ck, sizeof(ck),
                           &code) == NCM_QR_SCANNED, "802: 已扫码待确认");
    CHECK(code == 802, "802: 回传原码");
    CHECK(ncm_resp_qr_poll("{\"code\":800,\"message\":\"二维码过期\"}", NULL, 0, ck, sizeof(ck),
                           &code) == NCM_QR_EXPIRED, "800: 已过期");
    CHECK(code == 800, "800: 回传原码");

    const char *ok[] = { "MUSIC_U=zzz; Path=/" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", ok, 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "803: 授权成功");
    CHECK(code == 803 && strcmp(ck, "MUSIC_U=zzz") == 0, "803: 取到 cookie");

    CHECK(ncm_resp_qr_poll("{\"code\":301}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "301: 其他");
    CHECK(code == 301, "301: 回传原码");
    CHECK(ncm_resp_qr_poll("{\"code\":502}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "502: 其他");
    CHECK(ncm_resp_qr_poll("{\"code\":\"99999999999\"}", NULL, 0, ck, sizeof(ck), &code) ==
          NCM_QR_OTHER && code == 0, "字符串型 code 越界: 其他, 原码回传 0");
    CHECK(ncm_resp_qr_poll("{\"code\":99999999999}", NULL, 0, ck, sizeof(ck), &code) ==
          NCM_QR_OTHER, "超出 int 的码: 其他, 不崩");
    CHECK(code == 0, "超出 int 的码: 当作解析不出, 原码回传 0(不能强转出一个假码)");
    CHECK(ncm_resp_qr_poll("{\"code\":1e300}", NULL, 0, ck, sizeof(ck), &code) ==
          NCM_QR_OTHER && code == 0, "天文数字的码: 同上");
    CHECK(ncm_resp_qr_poll("<html>bad gateway</html>", NULL, 0, ck, sizeof(ck), &code) ==
          NCM_QR_OTHER, "非 JSON: 其他");
    CHECK(code == 0, "非 JSON: 原码回传 0");
    CHECK(ncm_resp_qr_poll(NULL, NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "NULL: 其他");
    CHECK(ncm_resp_qr_poll("{}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "没有 code: 其他");
    CHECK(ncm_resp_qr_poll("{\"code\":801}", NULL, 0, ck, sizeof(ck), NULL) == NCM_QR_WAIT_SCAN,
          "out_code 为空: 不写它");
    CHECK(ncm_resp_qr_poll("{\"code\":\"801\"}", NULL, 0, ck, sizeof(ck), &code) ==
          NCM_QR_WAIT_SCAN, "字符串型 code: 认");
    CHECK(ncm_resp_qr_poll("{\"code\":801,\"cookie\":\"MUSIC_U=x\"}", NULL, 0, ck, sizeof(ck),
                           &code) == NCM_QR_WAIT_SCAN && ck[0] == 0,
          "801 即使响应体带 cookie 串: 也不取");
}

static void test_poll_cookie(void)
{
    char ck[NCM_COOKIE_MAX];
    int code = 0;

    /* 实测的响应头形态: 一条响应里多条 Set-Cookie, 带各种属性 */
    const char *hdrs[] = {
        "NMTID=00Oxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; Max-Age=315360000; Path=/; Domain=.music.163.com",
        "MUSIC_U=00C4A%2FabcDEF0123456789-_xyz; Max-Age=1296000; Expires=Thu, 19 Nov 2026 00:00:00 GMT; Path=/; Domain=.music.163.com; HTTPOnly",
        "MUSIC_A=anonymous_token_here; Max-Age=1296000; Path=/; Domain=.music.163.com",
        "__csrf=0a1b2c3d4e5f; Path=/; Domain=.music.163.com",
    };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", hdrs, 4, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "多条 Set-Cookie: 授权成功");
    CHECK_STR(ck, "MUSIC_U=00C4A%2FabcDEF0123456789-_xyz; MUSIC_A=anonymous_token_here; "
                  "NMTID=00Oxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; __csrf=0a1b2c3d4e5f",
              "全部收进罐, 去掉属性; 与登录态有关的在前, 其余按出现顺序");

    /* 2026-11-28 实测的新流程: 下发的一组里没有 MUSIC_U, 有 MUSIC_R_U / MUSIC_R_T / MUSIC_A_T。
     * 形状照实测(名字、长度的大致量级、顺序), 值全是编的 —— 真实 cookie 的任何片段都不进仓库 */
    const char *fresh[] = {
        "NMTID=00OFAKETOKEN0123456789ABCDEFGHIJ; Max-Age=315360000; Path=/; Domain=.music.163.com",
        "MUSIC_A_T=1700000000000; Max-Age=1296000; Path=/; Domain=.music.163.com",
        "__remember_me=true; Max-Age=1296000; Path=/; Domain=.music.163.com",
        "MUSIC_R_U=FAKE0123456789ABCDEF0123456789; Max-Age=1296000; Path=/; Domain=.music.163.com; HTTPOnly",
        "MUSIC_R_T=1700000000001; Max-Age=1296000; Path=/; Domain=.music.163.com",
    };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", fresh, 5, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "新流程的一组 cookie: 授权成功");
    CHECK_STR(ck, "MUSIC_A_T=1700000000000; MUSIC_R_U=FAKE0123456789ABCDEF0123456789; "
                  "MUSIC_R_T=1700000000001; NMTID=00OFAKETOKEN0123456789ABCDEFGHIJ; __remember_me=true",
              "没有 MUSIC_U 也照样全收(有关的按出现顺序在前): 能不能当登录态用由后面的请求去问服务器");

    /* 同名以最后一条为准, 位置挪到末尾 */
    const char *twice[] = { "MUSIC_U=first; Path=/", "NMTID=n1", "MUSIC_U=second; Path=/" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", twice, 3, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "同名两条: 授权成功");
    CHECK_STR(ck, "MUSIC_U=second; NMTID=n1", "同名以最后一条为准");

    /* 每条 Set-Cookie 只认第一对, 后面的都是属性: 分号后面再出现 "MUSIC_U=" 也不算 */
    const char *attrs[] = {
        "XMUSIC_U=no; Path=/",
        "MUSIC_UX=no; Path=/",
        "__csrf=MUSIC_U:no; Path=/",
        "MUSIC_UX=no; Path=/; MUSIC_U=yes",
    };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", attrs, 4, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "名字相近的: 授权成功");
    CHECK_STR(ck, "XMUSIC_U=no; __csrf=MUSIC_U:no; MUSIC_UX=no",
              "各是各的 cookie; 属性位置上的 MUSIC_U=yes 不收");

    /* 条目里有 NULL、前面有空白 */
    const char *sp[] = { NULL, "  MUSIC_U=abc", NULL };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", sp, 3, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
          "带 NULL 条目与空白: 授权成功");
    CHECK_STR(ck, "MUSIC_U=abc", "空白前缀不影响");

    /* 一条 Set-Cookie 都没有: 罐是空串(调用方按失败处理)。响应体里的 cookie 串不看 */
    memset(ck, 'q', sizeof(ck));
    CHECK(ncm_resp_qr_poll("{\"code\":803,\"cookie\":\"MUSIC_U=x\"}", NULL, 0, ck, sizeof(ck),
                           &code) == NCM_QR_AUTHED, "没有 Set-Cookie: 仍是授权成功");
    CHECK(ck[0] == 0, "没有 Set-Cookie: 罐是空串");
    CHECK(ncm_resp_qr_poll("{\"code\":803}", NULL, 5, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          ck[0] == 0, "数组指针为空而条数非 0: 不崩, 罐是空串");

    /* 值里有回车 / 换行(会破坏或注入请求头): 那一条不收, 其余照收。
     * 2026-11-28 实测: 这里原先连空格、制表符也拒, 结果授权成功下发的 12 个 cookie 有 9 个被
     * 丢掉(关键的 MUSIC_R_U 也在内) —— 浏览器对 cookie 值是原样带回的, 所以只拦回车换行 */
    const char *ctl[] = {
        "MUSIC_U=abc\r\nX-Injected: 1; Path=/",
        "MUSIC_U=abc\rX-Injected: 1; Path=/",
        "MUSIC_U=abc\nX-Injected: 1; Path=/",
        "MUSIC_U=abc\r\n; Path=/",
    };
    for (size_t i = 0; i < sizeof(ctl) / sizeof(ctl[0]); i++) {
        CHECK(ncm_resp_qr_poll("{\"code\":803}", &ctl[i], 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED,
              "值里有回车换行: 状态仍是授权成功");
        CHECK(ck[0] == 0, "值里有回车换行: 这一条不收");
    }
    const char *bad_then_ok[] = { "MUSIC_U=bad\r\nvalue; Path=/", "MUSIC_A=good" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", bad_then_ok, 2, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_A=good") == 0, "第一条不合格: 不影响第二条");
    /* 空格、制表符、0x7F、逗号、竖线、引号: 原样收(网易云存账号信息的 P_INFO 之类值里就有空格) */
    const char *keep[] = {
        "MUSIC_U=a b; Path=/",
        "MUSIC_U=a\tb; Path=/",
        "MUSIC_U=ab\x7F" "cd; Path=/",
        "P_INFO=acct:abc@163.com|uname:x y|17:1; Path=/",
        "_ntes_nnid=0123456789abcdef,1700000000000; Path=/",
        "MUSIC_U=\"quoted\"; Path=/",
    };
    const char *expect[] = {
        "MUSIC_U=a b", "MUSIC_U=a\tb", "MUSIC_U=ab\x7F" "cd",
        "P_INFO=acct:abc@163.com|uname:x y|17:1", "_ntes_nnid=0123456789abcdef,1700000000000",
        "MUSIC_U=\"quoted\"",
    };
    for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
        CHECK(ncm_resp_qr_poll("{\"code\":803}", &keep[i], 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
              strcmp(ck, expect[i]) == 0, "值里有空格等: 原样收下");
    }

    /* 名字不合格: 不收 */
    const char *badname[] = { "MUSIC U=a; Path=/", "=v; Path=/", "a=b=c; Path=/" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", badname, 3, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strcmp(ck, "a=b=c") == 0, "名字含空格 / 名字为空: 不收; 值里的等号没问题");

    /* 放不下: 整条不收, 绝不截断(截断的 cookie 是一份坏掉的凭据) */
    const char *longv[] = { "MUSIC_U=abcdefghijklmnopqrstuvwxyz; Path=/" };
    memset(ck, 'w', sizeof(ck));
    CHECK(ncm_resp_qr_poll("{\"code\":803}", longv, 1, ck, 20, &code) == NCM_QR_AUTHED &&
          ck[0] == 0, "放不下: 罐是空的, 没有截断");
    /* 恰好放得下: "MUSIC_U=" 8 + 26 字符 + NUL = 35 */
    CHECK(ncm_resp_qr_poll("{\"code\":803}", longv, 1, ck, 35, &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_U=abcdefghijklmnopqrstuvwxyz") == 0, "恰好放得下: 完整收下");
    /* 差 1 字节(结尾的 NUL 放不下): 同样不收 */
    memset(ck, 'v', sizeof(ck));
    CHECK(ncm_resp_qr_poll("{\"code\":803}", longv, 1, ck, 34, &code) == NCM_QR_AUTHED &&
          ck[0] == 0, "差 1 字节放不下结尾 0: 不收");

    /* 值为空的一对 MUSIC_U=; → 不收 */
    const char *emptyv[] = { "MUSIC_U=; Path=/", "MUSIC_A=x" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", emptyv, 2, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_A=x") == 0, "值为空: 不收, 其余照收");

    /* 值 500 字节: 超过原先 320 的缓冲上限(排查时放宽到 1024), 完整收下 */
    char bighdr[1200];
    char longval[1100];
    for (size_t i = 0; i < 500; i++) longval[i] = (char)('a' + i % 26);
    longval[500] = 0;
    snprintf(bighdr, sizeof(bighdr), "MUSIC_U=%s; Path=/", longval);
    const char *big[] = { bighdr };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", big, 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strncmp(ck, "MUSIC_U=", 8) == 0 && strcmp(ck + 8, longval) == 0,
          "值 500 字节: 完整收下");
    /* 值 1016 字节: "MUSIC_U=" + 值 + 结尾 0 = 1025 > 1024, 不收 */
    memset(longval, 'x', sizeof(longval));
    longval[1016] = 0;
    snprintf(bighdr, sizeof(bighdr), "MUSIC_U=%s; Path=/", longval);
    CHECK(ncm_resp_qr_poll("{\"code\":803}", big, 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          ck[0] == 0, "值 1016 字节放不下: 不收");
    /* 值恰好 1015 字节: 放得下 */
    longval[1015] = 0;
    snprintf(bighdr, sizeof(bighdr), "MUSIC_U=%s; Path=/", longval);
    CHECK(ncm_resp_qr_poll("{\"code\":803}", big, 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strlen(ck) == 1023, "值恰好 1015 字节: 完整收下");
    /* 第一条放不下: 不留半截, 继续看第二条 */
    const char *big_then_small[] = { bighdr, "MUSIC_U=small; Path=/" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", big_then_small, 2, ck, 20, &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_U=small") == 0, "第一条放不下: 收下第二条");
    /* 罐装不下全部时先保住与登录态有关的: 一个无关的大 cookie 在前(自己放得下, 但放下它之后
     * 登录态相关的就放不下了), MUSIC_R_U 在后 —— 结果必须是留下 MUSIC_R_U */
    char filler[64];
    for (size_t i = 0; i < 40; i++) filler[i] = 'f';
    filler[40] = 0;
    snprintf(bighdr, sizeof(bighdr), "__csrf=%s; Path=/", filler);
    const char *keep_keys[] = { bighdr, "MUSIC_R_U=short; Path=/" };
    size_t big_len = strlen("__csrf=") + 40;
    size_t key_len = strlen("MUSIC_R_U=short");
    CHECK(big_len + 1 <= 60 && big_len + 2 + key_len + 1 > 60 && key_len + 2 + big_len + 1 > 60,
          "用例前提: 两个各自都放得下, 但放不下两个一起");
    memset(ck, 0, sizeof(ck));
    CHECK(ncm_resp_qr_poll("{\"code\":803}", keep_keys, 2, ck, 60, &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_R_U=short") == 0, "放不下时: 登录态相关的优先");

    /* 非 ASCII 字节照收(服务器给什么用什么) */
    const char *utf[] = { "MUSIC_U=caf\xC3\xA9-\xE4\xB8\xAD; Path=/" };
    CHECK(ncm_resp_qr_poll("{\"code\":803}", utf, 1, ck, sizeof(ck), &code) == NCM_QR_AUTHED &&
          strcmp(ck, "MUSIC_U=caf\xC3\xA9-\xE4\xB8\xAD") == 0, "值含非 ASCII 字节: 照收");

    /* 调用方的缓冲很小: 状态照常是授权成功, 一个字节都不能越界写
     * (用堆上精确大小的缓冲, 越界会被地址检查器抓到)。容量刚好装得下 "MUSIC_U=zzz" + 结尾 0
     * 才收, 差 1 个字节都不收 —— 长度让程序算, 不手数 */
    const char *want = "MUSIC_U=zzz";
    size_t full = strlen(want) + 1;
    CHECK(full == 12, "这对 cookie 连结尾 0 一共 12 字节(手数错了这里会先报出来)");
    for (size_t cap = 1; cap <= full + 2; cap++) {
        const char *one[] = { "MUSIC_U=zzz; Path=/" };
        char *tiny = malloc(cap);
        CHECK(tiny != NULL, "内存");
        if (tiny == NULL) break;
        memset(tiny, 0xEE, cap);
        ncm_qr_code_t r = ncm_resp_qr_poll("{\"code\":803}", one, 1, tiny, cap, &code);
        CHECK(r == NCM_QR_AUTHED, "缓冲很小: 授权成功");
        if (cap < full) {
            CHECK(tiny[0] == 0, "缓冲很小: 罐是空的, 不越界");
        } else {
            CHECK(strcmp(tiny, want) == 0, "缓冲够: 完整收下");
        }
        free(tiny);
    }

    /* ---- 往罐里加: 同名覆盖并挪到末尾; 放不下就拒绝, 原来的留着 ---- */
    char jar[16];
    strcpy(jar, "");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "a=1; Path=/") == true, "加第一对");
    CHECK_STR(jar, "a=1", "罐: a=1");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "b=2") == true, "加第二对");
    CHECK_STR(jar, "a=1; b=2", "罐: a=1; b=2");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "a=9; Path=/") == true, "同名覆盖");
    CHECK_STR(jar, "b=2; a=9", "同名: 以新的为准, 挪到末尾");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "c=33333333") == false, "放不下: 拒绝");
    CHECK_STR(jar, "b=2; a=9", "放不下: 原来的内容不变");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "b=123456789012") == false, "新值放不下: 拒绝");
    CHECK_STR(jar, "b=2; a=9", "新值放不下: 旧的那一条留着");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), NULL) == false, "NULL: 拒绝");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "") == false, "空串: 拒绝");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "bad=x\ry") == false, "值里有回车: 拒绝");
    CHECK_STR(jar, "b=2; a=9", "值里有回车: 拒绝后罐没变");
    strcpy(jar, "");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "bad=x y") == true, "值里有空格: 照收");
    CHECK_STR(jar, "bad=x y", "值里有空格: 原样");
    strcpy(jar, "b=2; a=9");
    CHECK(ncm_resp_cookie_jar_add(jar, 0, "z=1") == false, "容量为 0: 拒绝");
    CHECK(ncm_resp_cookie_jar_add(NULL, 16, "z=1") == false, "罐为空指针: 拒绝");
    CHECK_STR(jar, "b=2; a=9", "一次次拒绝之后罐没变");
    /* 覆盖后变短 / 变长 */
    char jar2[20];                            /* "aa=1; bb=22222222" 15 个字符 + 结尾 0 */
    strcpy(jar, "aa=111; bb=2");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "aa=1") == true, "覆盖成更短的值");
    CHECK_STR(jar, "bb=2; aa=1", "覆盖成更短的值");
    strcpy(jar2, "aa=1; bb=2");
    CHECK(ncm_resp_cookie_jar_add(jar2, sizeof(jar2), "bb=22222222") == true, "覆盖成更长的值(放得下)");
    CHECK_STR(jar2, "aa=1; bb=22222222", "覆盖成更长的值");
    /* 容量按程序算出来的算: 覆盖后 "aa=1; bb=2222222222" 连结尾 0 正好 20 字节(= jar2 的容量) */
    strcpy(jar2, "aa=1; bb=2");
    CHECK(ncm_resp_cookie_jar_add(jar2, sizeof(jar2), "bb=2222222222") == true, "覆盖后正好填满");
    CHECK_STR(jar2, "aa=1; bb=2222222222", "覆盖后正好填满");
    /* 再长一位就放不下: 拒绝, 旧值留着 */
    CHECK(ncm_resp_cookie_jar_add(jar2, sizeof(jar2), "bb=22222222222") == false, "覆盖后放不下: 拒绝");
    CHECK_STR(jar2, "aa=1; bb=2222222222", "覆盖后放不下: 旧值留着");
    /* 用一个精确大小的缓冲: 容量差 1 字节时拒绝, 正好时收下 */
    const char *target = "aa=1; bb=22222222";
    size_t need = strlen(target) + 1;
    char *exact = malloc(need);
    CHECK(exact != NULL, "内存");
    if (exact != NULL) {
        strcpy(exact, "aa=1; bb=2");
        CHECK(ncm_resp_cookie_jar_add(exact, need - 1, "bb=22222222") == false, "容量差 1: 拒绝");
        CHECK_STR(exact, "aa=1; bb=2", "容量差 1: 旧值留着");
        CHECK(ncm_resp_cookie_jar_add(exact, need, "bb=22222222") == true, "容量刚好: 收下");
        CHECK_STR(exact, target, "容量刚好: 收下");
        free(exact);
    }
    /* 只有一对时覆盖 */
    strcpy(jar, "x=1");
    CHECK(ncm_resp_cookie_jar_add(jar, sizeof(jar), "x=2") == true, "只有一对时覆盖");
    CHECK_STR(jar, "x=2", "只有一对时覆盖");
    /* 只有一对、且放不下新值: 旧的留着 */
    CHECK(ncm_resp_cookie_jar_add(jar, 5, "x=12345") == false, "只有一对且放不下: 拒绝");
    CHECK_STR(jar, "x=2", "只有一对且放不下: 旧值留着");
    /* 差 2 字节(正好差一个分隔符): 拒绝, 绝不留下一个被截断的值。用另一个罐, 不搅乱上面的 */
    {
        char jar3[16];
        strcpy(jar3, "a=1");
        CHECK(ncm_resp_cookie_jar_add(jar3, 11, "bb=2222") == false, "差 2 字节: 拒绝");
        CHECK_STR(jar3, "a=1", "差 2 字节: 罐不变, 没有截断的值");
        CHECK(ncm_resp_cookie_jar_add(jar3, 13, "bb=2222") == true, "够了就收下");
        CHECK_STR(jar3, "a=1; bb=2222", "够了就收下");
    }

    /* ---- 给日志看的名字一览: 只有名字和值的长度 ---- */
    char names[64];
    char bigjar[160];
    strcpy(bigjar, "MUSIC_U=abcdef; NMTID=00O");
    ncm_resp_cookie_jar_names(bigjar, names, sizeof(names));
    CHECK_STR(names, "MUSIC_U=6; NMTID=3", "名字一览");
    ncm_resp_cookie_jar_names("", names, sizeof(names));
    CHECK_STR(names, "", "空罐: 空串");
    ncm_resp_cookie_jar_names(NULL, names, sizeof(names));
    CHECK_STR(names, "", "空指针: 空串");
    ncm_resp_cookie_jar_names(bigjar, names, 0);
    CHECK(true, "容量为 0: 不崩");
    ncm_resp_cookie_jar_names(bigjar, NULL, sizeof(names));
    CHECK(true, "输出指针为空: 不崩");
    ncm_resp_cookie_jar_names(bigjar, names, 10);
    CHECK(strlen(names) < 10, "容量很小: 截断但不越界");
    /* ---- 从罐里取值 ---- */
    strcpy(bigjar, "MUSIC_U=abc def; NMTID=00O; __csrf=0123456789abcdef0123456789abcdef");
    char v[64];
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_U", v, sizeof(v)) == true && strcmp(v, "abc def") == 0,
          "取值: 值里的空格也在");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "NMTID", v, sizeof(v)) == true && strcmp(v, "00O") == 0,
          "取值: 中间那一对");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "__csrf", v, sizeof(v)) == true &&
          strcmp(v, "0123456789abcdef0123456789abcdef") == 0, "取值: 最后一对");
    v[0] = 'z';
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC", v, sizeof(v)) == false && v[0] == 0,
          "没有这一对: false, 输出清空(不会只按前缀匹配)");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_UX", v, sizeof(v)) == false, "名字要整个对上");
    v[0] = 'z';
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_U", v, 7) == false && v[0] == 0, "放不下: false, 输出清空");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_U", v, 8) == true && strcmp(v, "abc def") == 0,
          "正好放得下(7 个字符 + 结尾 0)");
    CHECK(ncm_resp_cookie_jar_get("", "MUSIC_U", v, sizeof(v)) == false, "空罐: false");
    CHECK(ncm_resp_cookie_jar_get(NULL, "MUSIC_U", v, sizeof(v)) == false, "空指针: false");
    CHECK(ncm_resp_cookie_jar_get(bigjar, NULL, v, sizeof(v)) == false, "名字为空指针: false");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_U", NULL, sizeof(v)) == false, "输出为空指针: false");
    CHECK(ncm_resp_cookie_jar_get(bigjar, "MUSIC_U", v, 0) == false, "容量为 0: false");
    CHECK(ncm_resp_cookie_jar_get("x=1; y", "y", v, sizeof(v)) == false, "没有等号的残段: false");

    /* ---- 体检: 名字、长度、值里各类字节的个数 —— 不含值的内容 ---- */
    char diag[160];
    /* 值 = "ab cd<TAB>ef<DEL>ghé ij": 16 个字节(é 是 2 个), 空白 3(空格、制表符、空格), 0x7F 1 个, 非 ASCII 2 个 */
    const char *dv = "ab cd\tef\x7F" "gh\xC3\xA9 ij";
    CHECK(strlen(dv) == 16, "用例前提: 值是 16 个字节(手数错了这里会先报出来)");
    char dh[96];
    snprintf(dh, sizeof(dh), "MUSIC_R_U=%s; Max-Age=1296000; Path=/", dv);
    ncm_resp_cookie_diag(dh, diag, sizeof(diag));
    {
        char want_diag[96];
        snprintf(want_diag, sizeof(want_diag), "name=MUSIC_R_U vlen=16 hdr=%u ctl=0 sp=3 del=1 hi=2",
                 (unsigned)strlen(dh));
        CHECK_STR(diag, want_diag, "体检: 名字、值的长度、各类字节的个数(没有值的内容)");
    }
    const char *dh2 = "MUSIC_U=abc\r\nX: 1; Path=/";
    ncm_resp_cookie_diag(dh2, diag, sizeof(diag));
    {
        char want_diag[96];
        snprintf(want_diag, sizeof(want_diag),
                 "name=MUSIC_U vlen=9 hdr=%u ctl=2 sp=1 del=0 hi=0", (unsigned)strlen(dh2));
        CHECK_STR(diag, want_diag, "体检: 回车换行计入 ctl");
    }
    ncm_resp_cookie_diag("Path=/", diag, sizeof(diag));
    CHECK_STR(diag, "name=Path vlen=1 hdr=6 ctl=0 sp=0 del=0 hi=0", "体检: 值是 1 个字符");
    ncm_resp_cookie_diag("Secure", diag, sizeof(diag));
    CHECK_STR(diag, "name=Secure vlen=6 hdr=6 ctl=0 sp=0 del=0 hi=0",
              "体检: 没有等号的整条当名字(这种串本来就没有值)");
    ncm_resp_cookie_diag("", diag, sizeof(diag));
    CHECK_STR(diag, "name= vlen=0 hdr=0 ctl=0 sp=0 del=0 hi=0", "体检: 空串");
    ncm_resp_cookie_diag(NULL, diag, sizeof(diag));
    CHECK_STR(diag, "", "体检: 空指针 → 空串");
    ncm_resp_cookie_diag("a=b", NULL, 16);
    ncm_resp_cookie_diag("a=b", diag, 0);
    CHECK(true, "体检: 输出为空指针 / 容量 0 不崩");
    /* 值的内容不会出现在一览里 */
    strcpy(bigjar, "SECRETNAMEHERE=secretvalue42");
    ncm_resp_cookie_jar_names(bigjar, names, sizeof(names));
    CHECK_STR(names, "SECRETNAMEHERE=13", "名字 + 长度, 没有值的内容");
}

/* ==================== 风控(2026-11-28 用户实测: 扫码后返回 8821) ==================== */
static void test_poll_verify(void)
{
    char ck[NCM_COOKIE_MAX];
    int code = -1;

    /* 8821 / -462 / 8810 是风控: 单独一类, 不算"其他"; 状态是它, 不取 cookie */
    const char *hdrs[] = { "NMTID=00Oabc; Max-Age=315360000; Path=/", "MUSIC_U=not-yours; Path=/" };
    const int codes[] = { 8821, -462, 8810 };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        char body[160];
        snprintf(body, sizeof(body), "{\"code\":%d,\"message\":\"需要行为验证码验证\"}", codes[i]);
        memset(ck, 'k', sizeof(ck));
        ncm_qr_code_t r = ncm_resp_qr_poll(body, hdrs, 2, ck, sizeof(ck), &code);
        CHECK(r == NCM_QR_VERIFY, "风控码: 归为 NCM_QR_VERIFY");
        CHECK(code == codes[i], "风控码: 原码回传");
        CHECK(ck[0] == 0, "风控码: 不取 cookie(即使响应里有 MUSIC_U)");
    }
    /* 字符串型的也算 */
    CHECK(ncm_resp_qr_poll("{\"code\":\"8821\"}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_VERIFY &&
          code == 8821, "字符串型风控码: 也认");
    /* 普通的未知码仍是"其他" */
    CHECK(ncm_resp_qr_poll("{\"code\":400}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "400: 其他");
    CHECK(ncm_resp_qr_poll("{\"code\":8822}", NULL, 0, ck, sizeof(ck), &code) == NCM_QR_OTHER,
          "8822: 其他(只认已知的两个)");

    /* 被拒时的说明、验证地址、验证类型 */
    ncm_qr_detail_t d;
    memset(&d, 0x5A, sizeof(d));
    ncm_resp_qr_detail("{\"code\":-462,\"message\":\"请完成验证操作\",\"verifyType\":40,"
                       "\"verifyUrl\":\"https://st.music.163.com/encrypt-pages/index.html?x=1\"}",
                       &d);
    CHECK_STR(d.message, "请完成验证操作", "说明文字");
    CHECK_STR(d.url, "https://st.music.163.com/encrypt-pages/index.html?x=1", "验证地址");
    CHECK(d.verify_type == 40, "验证类型");
    /* 没有 verifyUrl 时取 redirectUrl */
    ncm_resp_qr_detail("{\"code\":8821,\"message\":\"请切换其他登录方式或升级新版本再试\","
                       "\"redirectUrl\":\"https://qa-yyy.igame.163.com/a\"}", &d);
    CHECK_STR(d.message, "请切换其他登录方式或升级新版本再试", "说明文字(8821)");
    CHECK_STR(d.url, "https://qa-yyy.igame.163.com/a", "没有 verifyUrl 时取 redirectUrl");
    CHECK(d.verify_type == 0, "没有验证类型: 0");
    /* 都没有 */
    ncm_resp_qr_detail("{\"code\":8821}", &d);
    CHECK(d.message[0] == 0 && d.url[0] == 0 && d.verify_type == 0, "都没有: 全空");
    /* 说明里的换行换成空格(它要进日志); 类型不对的字段忽略 */
    ncm_resp_qr_detail("{\"message\":\"a\\nb\\tc\",\"verifyUrl\":123,\"verifyType\":\"40\"}", &d);
    CHECK_STR(d.message, "a b c", "控制字符换成空格");
    CHECK(d.url[0] == 0 && d.verify_type == 0, "类型不对的字段忽略");
    /* 超长按字符边界截断 */
    char big[1400];
    char *p = big;
    p += sprintf(p, "{\"message\":\"");
    for (int i = 0; i < 200; i++) p += sprintf(p, "测");
    p += sprintf(p, "\",\"redirectUrl\":\"");
    for (int i = 0; i < 200; i++) p += sprintf(p, "u");
    p += sprintf(p, "\"}");
    ncm_resp_qr_detail(big, &d);
    size_t n = strlen(d.message);
    CHECK(n == 93 && n % 3 == 0, "超长说明: 截在字符边界(96 字节的缓冲放 31 个汉字 = 93 字节)");
    CHECK(strlen(d.url) == sizeof(d.url) - 1, "超长地址: 截到上限");
    /* 坏输入 */
    ncm_resp_qr_detail("nope", &d);
    CHECK(d.message[0] == 0 && d.url[0] == 0, "坏 JSON: 全空");
    ncm_resp_qr_detail(NULL, &d);
    CHECK(d.message[0] == 0, "NULL: 全空");
    ncm_resp_qr_detail("{\"message\":\"x\"}", NULL);
    CHECK(true, "输出指针为空: 不崩");
}

/* ==================== M3: 歌单 / 歌曲详情 / 播放地址 ====================
 * 样例按社区已知的网易云返回结构构造(名字、id、地址全是编的); 真实形态以板上探测为准 */
static void test_m3_playlist(void)
{
    ncm_playlist_t pl;

    /* 用户歌单列表: specialType == 5 的那个是"喜欢的音乐"(实测它通常排第一个) */
    char json[1200];
    snprintf(json, sizeof(json), "%s",
        "{\"code\":200,\"more\":false,\"playlist\":["
        "{\"id\":700000001,\"name\":\"自建歌单\",\"trackCount\":12,\"specialType\":0,\"creator\":{\"userId\":273000001}},"
        "{\"id\":273000001,\"name\":\"某人喜欢的音乐\",\"trackCount\":328,\"specialType\":5,\"creator\":{\"userId\":273000001,\"nickname\":\"某人\"}},"
        "{\"id\":700000002,\"name\":\"也叫喜欢的音乐\",\"trackCount\":3,\"specialType\":0}]}");
    CHECK(ncm_resp_liked_playlist(json, &pl) == NCM_RESP_OK, "歌单列表: 解析成功");
    CHECK(pl.id == 273000001ULL, "歌单列表: 取 specialType 5 的那个");
    CHECK_STR(pl.name, "某人喜欢的音乐", "歌单列表: 歌单名");
    CHECK(pl.track_count == 328 && pl.special_type == 5, "歌单列表: 歌曲数、类型");

    /* 没有 specialType 字段: 退到"名字以'喜欢的音乐'结尾的第一个" */
    snprintf(json, sizeof(json), "%s",
        "{\"code\":200,\"playlist\":[{\"id\":1,\"name\":\"甲\"},{\"id\":2,\"name\":\"乙喜欢的音乐\"},"
        "{\"id\":3,\"name\":\"丙喜欢的音乐\"}]}");
    CHECK(ncm_resp_liked_playlist(json, &pl) == NCM_RESP_OK && pl.id == 2 && pl.special_type == -1,
          "没有 specialType: 取名字像的那个");
    /* 名字要"以'喜欢的音乐'结尾": 只是含着这几个字的不算 */
    snprintf(json, sizeof(json), "%s",
        "{\"code\":200,\"playlist\":[{\"id\":1,\"name\":\"喜欢的音乐合集\"},{\"id\":2,\"name\":\"丁喜欢的音乐\"}]}");
    CHECK(ncm_resp_liked_playlist(json, &pl) == NCM_RESP_OK && pl.id == 2, "名字要结尾对得上: 含着不算");
    /* 都不像: 取第一个 */
    snprintf(json, sizeof(json), "%s", "{\"code\":200,\"playlist\":[{\"id\":9,\"name\":\"随便\"}]}");
    CHECK(ncm_resp_liked_playlist(json, &pl) == NCM_RESP_OK && pl.id == 9, "都不像: 取第一个");
    /* 坏情形 */
    CHECK(ncm_resp_liked_playlist("{\"code\":200,\"playlist\":[]}", &pl) == NCM_RESP_BAD_SHAPE, "空列表");
    CHECK(ncm_resp_liked_playlist("{\"code\":301,\"playlist\":[{\"id\":9}]}", &pl) == NCM_RESP_BAD_SHAPE,
          "code 301(未登录)");
    CHECK(ncm_resp_liked_playlist("nope", &pl) == NCM_RESP_BAD_JSON, "坏 JSON");
    CHECK(ncm_resp_liked_playlist(NULL, &pl) == NCM_RESP_BAD_JSON, "NULL");
    CHECK(ncm_resp_liked_playlist("{}", NULL) == NCM_RESP_BAD_JSON, "输出指针为空");
    /* 字符串型的 id / code 也认; 歌单名里的控制字符换成空格 */
    snprintf(json, sizeof(json), "%s",
        "{\"code\":\"200\",\"playlist\":[{\"id\":\"123\",\"name\":\"a\tb\",\"specialType\":5,\"trackCount\":\"7\"}]}");
    CHECK(ncm_resp_liked_playlist(json, &pl) == NCM_RESP_OK && pl.id == 123 && pl.track_count == 7 &&
          strcmp(pl.name, "a b") == 0, "字符串型的 id / code / trackCount");

    /* 歌单详情 → 全部歌曲 id */
    snprintf(json, sizeof(json), "%s",
        "{\"playlist\":{\"id\":273000001,\"name\":\"某人喜欢的音乐\",\"trackCount\":5,"
        "\"trackIds\":[{\"id\":11,\"v\":3},{\"id\":12},{\"id\":13},{\"id\":\"14\"},{\"nope\":1}],"
        "\"tracks\":[{\"id\":11}]},\"code\":200}");
    uint64_t ids[8];
    size_t count = 99;
    uint32_t total = 0;
    CHECK(ncm_resp_playlist_track_ids(json, ids, 8, &count, &total) == NCM_RESP_OK, "歌单详情: 解析成功");
    CHECK(count == 4 && ids[0] == 11 && ids[1] == 12 && ids[2] == 13 && ids[3] == 14, "歌单详情: 全部 id(没有 id 的条目跳过)");
    CHECK(total == 5, "歌单详情: trackCount");
    /* 放不下: 只写 max 个, 不越界(堆上精确大小); count = max */
    uint64_t *small = malloc(2 * sizeof(uint64_t));
    CHECK(small != NULL, "内存");
    if (small != NULL) {
        CHECK(ncm_resp_playlist_track_ids(json, small, 2, &count, &total) == NCM_RESP_OK && count == 2 &&
              small[0] == 11 && small[1] == 12 && total == 5, "放不下: 只写 max 个, total 照实");
        free(small);
    }
    /* 没有 trackCount: total = 写入的个数 */
    snprintf(json, sizeof(json), "%s", "{\"playlist\":{\"trackIds\":[{\"id\":1},{\"id\":2}]},\"code\":200}");
    CHECK(ncm_resp_playlist_track_ids(json, ids, 8, &count, &total) == NCM_RESP_OK && total == 2,
          "没有 trackCount: total = 个数");
    CHECK(ncm_resp_playlist_track_ids(json, ids, 8, &count, NULL) == NCM_RESP_OK, "total 可空");
    CHECK(ncm_resp_playlist_track_ids("{\"code\":200,\"playlist\":{}}", ids, 8, &count, &total) == NCM_RESP_BAD_SHAPE,
          "没有 trackIds");
    /* 响应的 code 不是 200(登录态失效): 即使带着 trackIds 也不采信 */
    CHECK(ncm_resp_playlist_track_ids("{\"code\":301,\"playlist\":{\"trackIds\":[{\"id\":1}]}}", ids, 8, &count,
                                      &total) == NCM_RESP_BAD_SHAPE && count == 0, "歌单详情: code 301 不采信");
    CHECK(ncm_resp_playlist_track_ids("nope", ids, 8, &count, &total) == NCM_RESP_BAD_JSON, "坏 JSON");
    CHECK(ncm_resp_playlist_track_ids(NULL, ids, 8, &count, &total) == NCM_RESP_BAD_JSON, "NULL");
}

static void test_m3_songs(void)
{
    ncm_song_info_t s[4];
    size_t count = 0, skipped = 0;
    char json[2400];

    /* songs[] + privileges[] 同序 */
    snprintf(json, sizeof(json), "%s",
        "{\"privileges\":["
        "{\"id\":101,\"fee\":0,\"st\":0,\"pl\":320000,\"maxbr\":999000,\"maxbrLevel\":\"exhigh\"},"
        "{\"id\":102,\"fee\":1,\"st\":0,\"pl\":320000,\"maxbr\":999000},"
        "{\"id\":103,\"fee\":0,\"st\":-200,\"pl\":0},"
        "{\"id\":104,\"fee\":4,\"st\":0,\"pl\":0}],"
        "\"code\":200,\"songs\":["
        "{\"id\":101,\"name\":\"第一首\",\"ar\":[{\"id\":1,\"name\":\"甲\"}],\"al\":{\"id\":9,\"name\":\"专辑\"},\"dt\":269000,\"fee\":0},"
        "{\"id\":102,\"name\":\"第二首\",\"ar\":[{\"id\":2,\"name\":\"乙\"},{\"id\":3,\"name\":\"丙\"}],\"dt\":\"180000\",\"fee\":1},"
        "{\"id\":103,\"name\":\"下架的歌\",\"ar\":[],\"dt\":100000,\"fee\":0},"
        "{\"id\":\"104\",\"name\":\"要买的\",\"artists\":[{\"name\":\"丁\"}],\"fee\":4}]}");
    CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK, "歌曲详情: 解析成功");
    CHECK(count == 4 && skipped == 0, "歌曲详情: 4 首");
    CHECK(s[0].id == 101 && strcmp(s[0].name, "第一首") == 0 && strcmp(s[0].artist, "甲") == 0 &&
          s[0].duration_ms == 269000 && s[0].fee == 0 && s[0].priv_known && s[0].playable,
          "第一首: 名字、第一位歌手、时长、免费、可播");
    CHECK(s[1].artist[0] != 0 && strcmp(s[1].artist, "乙") == 0 && s[1].duration_ms == 180000 && s[1].fee == 1 &&
          s[1].playable, "第二首: 只取第一位歌手, VIP 歌但对这个账号可播");
    CHECK(s[2].priv_known && !s[2].playable && s[2].artist[0] == 0, "第三首: st<0 且 pl=0 → 不可播; 没有歌手");
    CHECK(s[3].id == 104 && !s[3].playable && strcmp(s[3].artist, "丁") == 0 && s[3].duration_ms == 0,
          "第四首: 字符串 id、老形态的 artists、没有 dt");

    /* privileges 与 songs 不同序: 按 id 对应 */
    snprintf(json, sizeof(json), "%s",
        "{\"songs\":[{\"id\":201,\"name\":\"a\"},{\"id\":202,\"name\":\"b\"}],"
        "\"privileges\":[{\"id\":202,\"st\":0,\"pl\":1},{\"id\":201,\"st\":-200,\"pl\":320000}],\"code\":200}");
    CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK && count == 2 &&
          s[0].priv_known && !s[0].playable && s[1].playable, "privileges 乱序: 按 id 对应");
    /* st 不为 0(没权限)时, 即使 pl > 0 也算不可播 —— 可播性要 st 和 pl 两个条件都满足 */
    snprintf(json, sizeof(json), "%s",
        "{\"songs\":[{\"id\":203,\"name\":\"x\"}],\"privileges\":[{\"id\":203,\"st\":1,\"pl\":320000}],\"code\":200}");
    CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK && count == 1 &&
          s[0].priv_known && !s[0].playable, "st 不为 0、pl 大于 0: 不可播");
    snprintf(json, sizeof(json), "%s",
        "{\"songs\":[{\"id\":204,\"name\":\"x\"}],\"privileges\":[{\"id\":204,\"st\":0,\"pl\":0}],\"code\":200}");
    CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK && count == 1 &&
          s[0].priv_known && !s[0].playable, "st 为 0、pl 为 0: 不可播");
    /* 没有 privileges: 可播性未知(priv_known 假), 其余照常 */
    snprintf(json, sizeof(json), "%s", "{\"songs\":[{\"id\":301,\"name\":\"c\"}],\"code\":200}");
    CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK && count == 1 &&
          !s[0].priv_known && !s[0].playable && s[0].fee == -1 && s[0].name[0] == 'c',
          "没有 privileges: 可播性未知");
    /* 放不下 / 没有 id 的条目: 数进 skipped, 不输出 */
    snprintf(json, sizeof(json), "%s",
        "{\"songs\":[{\"id\":1,\"name\":\"a\"},{\"name\":\"没有id\"},{\"id\":2},{\"id\":3}],\"code\":200}");
    CHECK(ncm_resp_songs_detail(json, s, 2, &count, &skipped) == NCM_RESP_OK && count == 2 && skipped == 2,
          "放不下的和没有 id 的: 计入 skipped");
    /* 歌名 / 歌手超长: 按字符边界截断 */
    {
        char nm[400], ar[400];
        for (size_t i = 0; i < 120; i++) { nm[3 * i] = '\xE6'; nm[3 * i + 1] = '\xB5'; nm[3 * i + 2] = '\x8B'; }
        nm[360] = 0;
        for (size_t i = 0; i < 120; i++) ar[i] = 'z';
        ar[120] = 0;
        snprintf(json, sizeof(json), "{\"songs\":[{\"id\":1,\"name\":\"%s\",\"ar\":[{\"name\":\"%s\"}],\"dt\":1}],\"code\":200}",
                 nm, ar);
        CHECK(ncm_resp_songs_detail(json, s, 4, &count, &skipped) == NCM_RESP_OK &&
              strlen(s[0].name) == sizeof(s[0].name) - 1 - 2 && strlen(s[0].name) % 3 == 0 &&
              strlen(s[0].artist) == sizeof(s[0].artist) - 1,
              "超长歌名(96 字节放不下 32 个汉字 → 31 个 = 93 字节)、超长歌手(截到 95)");
    }
    /* 坏情形 */
    CHECK(ncm_resp_songs_detail("{\"code\":200}", s, 4, &count, &skipped) == NCM_RESP_BAD_SHAPE, "没有 songs");
    CHECK(ncm_resp_songs_detail("{\"code\":301,\"songs\":[]}", s, 4, &count, &skipped) == NCM_RESP_BAD_SHAPE, "301");
    CHECK(ncm_resp_songs_detail("nope", s, 4, &count, &skipped) == NCM_RESP_BAD_JSON, "坏 JSON");
    CHECK(ncm_resp_songs_detail(NULL, s, 4, &count, &skipped) == NCM_RESP_BAD_JSON, "NULL");
    CHECK(ncm_resp_songs_detail("{}", NULL, 4, &count, &skipped) == NCM_RESP_BAD_JSON, "输出指针为空");
    CHECK(ncm_resp_songs_detail("{}", s, 4, NULL, &skipped) == NCM_RESP_BAD_JSON, "count 指针为空");
    CHECK(ncm_resp_songs_detail("{}", s, 4, &count, NULL) == NCM_RESP_BAD_SHAPE, "skipped 可空");
}

static void test_m3_song_url(void)
{
    ncm_song_url_t u;
    char json[1400];

    /* 正常: 地址带 query(防盗链参数), 要剥掉; 试听标记为空 */
    snprintf(json, sizeof(json), "%s",
        "{\"data\":[{\"id\":101,\"url\":\"http://m701.music.126.net/2026/abc/0606/file.mp3?vuutv=FAKE&authSecret=FAKE\","
        "\"br\":320000,\"size\":10781622,\"md5\":\"x\",\"code\":200,\"expi\":1200,\"type\":\"mp3\",\"fee\":0,"
        "\"freeTrialInfo\":null,\"level\":\"exhigh\",\"encodeType\":\"mp3\"}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK, "播放地址: 解析成功");
    CHECK(u.ok && u.code == 200, "播放地址: ok");
    CHECK_STR(u.url, "http://m701.music.126.net/2026/abc/0606/file.mp3", "播放地址: 剥掉 query");
    CHECK(u.br == 320000 && u.size == 10781622ULL && !u.trial && strcmp(u.level, "exhigh") == 0 &&
          strcmp(u.type, "mp3") == 0 && u.expi_s == 1200,
          "播放地址: 码率、大小、不是试听、音质等级、格式、有效期");
    /* 播不了: 地址为空, code 404 —— 这是有效结论(不是解析失败) */
    snprintf(json, sizeof(json), "%s",
        "{\"data\":[{\"id\":102,\"url\":null,\"br\":0,\"size\":0,\"code\":404,\"freeTrialInfo\":null}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && !u.ok && u.code == 404 && u.url[0] == 0,
          "播不了: ok 假, code 404");
    /* 试听片段: freeTrialInfo 是个对象 */
    snprintf(json, sizeof(json), "%s",
        "{\"data\":[{\"id\":103,\"url\":\"http://x/y.mp3\",\"code\":200,\"br\":128000,"
        "\"freeTrialInfo\":{\"start\":0,\"end\":30}}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && u.ok && u.trial, "试听片段: trial 真");
    CHECK(u.type[0] == 0 && u.expi_s == 0, "播放地址: 没有 type / expi 字段时是空串 / 0");
    /* 这首歌的 code 不是 200(没权限 / 下架), 却带着地址: 不算能播 */
    snprintf(json, sizeof(json), "%s",
        "{\"data\":[{\"id\":105,\"url\":\"http://x/y.mp3\",\"code\":500}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && !u.ok && u.code == 500, "每首歌的 code 是 500: ok 假");
    /* code 200 但地址是空串: 播不了 */
    snprintf(json, sizeof(json), "%s", "{\"data\":[{\"id\":104,\"url\":\"\",\"code\":200}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && !u.ok, "空串地址: ok 假");
    /* 响应体的 code 不是 200(登录态失效时见过 301): 形态不对, 但 code 记下来 */
    snprintf(json, sizeof(json), "%s", "{\"code\":301,\"data\":null}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_BAD_SHAPE && !u.ok && u.code == 301, "响应 code 301");
    snprintf(json, sizeof(json), "%s", "{\"code\":200,\"data\":[]}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_BAD_SHAPE && !u.ok, "data 为空");
    /* 响应的 code 不是 200, 但 data 里带着"能播"的那一条: 整个响应不采信 */
    snprintf(json, sizeof(json), "%s",
        "{\"code\":301,\"data\":[{\"url\":\"http://x/y.mp3\",\"code\":200}]}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_BAD_SHAPE && !u.ok && u.code == 301,
          "响应 code 301 但带着地址: 不采信");
    /* 地址比缓冲还长: 不给(截断的地址是坏的) */
    {
        char longurl[700];
        longurl[0] = 0;
        for (size_t i = 0; i < 600; i++) longurl[i] = 'a';
        longurl[600] = 0;
        snprintf(json, sizeof(json), "{\"data\":[{\"url\":\"http://h/%s.mp3\",\"code\":200}],\"code\":200}", longurl);
        CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && !u.ok && u.url[0] == 0, "地址太长: 不给, 不截断");
    }
    CHECK(ncm_resp_song_url("nope", &u) == NCM_RESP_BAD_JSON, "坏 JSON");
    CHECK(ncm_resp_song_url(NULL, &u) == NCM_RESP_BAD_JSON, "NULL");
    CHECK(ncm_resp_song_url("{}", NULL) == NCM_RESP_BAD_JSON, "输出指针为空");
    /* 字符串型的 code / br */
    snprintf(json, sizeof(json), "%s",
        "{\"data\":[{\"url\":\"http://h/a.mp3\",\"code\":\"200\",\"br\":\"128000\",\"size\":\"1234\"}],\"code\":200}");
    CHECK(ncm_resp_song_url(json, &u) == NCM_RESP_OK && u.ok && u.code == 200 && u.br == 128000 && u.size == 1234,
          "字符串型的 code / br / size");
}

static void test_m3_like_ids(void)
{
    uint64_t ids[6];
    size_t n = 0;
    /* 正常(值是编的) */
    CHECK(ncm_resp_like_ids("{\"ids\":[11,22,33,44,55],\"checkPoint\":1610000000000,\"code\":200}", ids, 6, &n) == NCM_RESP_OK,
          "喜欢列表: 解析成功");
    CHECK(n == 5 && ids[0] == 11 && ids[4] == 55, "喜欢列表: 5 个 id");
    /* 放不下: 只写入前 max 个, 多的不计 */
    CHECK(ncm_resp_like_ids("{\"ids\":[1,2,3,4,5,6,7],\"code\":200}", ids, 6, &n) == NCM_RESP_OK && n == 6,
          "喜欢列表: 超过上限只留前 6 个");
    /* 空列表是有效结论 */
    CHECK(ncm_resp_like_ids("{\"ids\":[],\"code\":200}", ids, 6, &n) == NCM_RESP_OK && n == 0, "喜欢列表: 空");
    /* 字符串型的 id、坏元素跳过 */
    CHECK(ncm_resp_like_ids("{\"ids\":[\"7\",\"x\",8,null],\"code\":200}", ids, 6, &n) == NCM_RESP_OK &&
          n == 2 && ids[0] == 7 && ids[1] == 8, "喜欢列表: 字符串型的 id, 坏元素跳过");
    /* 没登录(301)、形态不对 */
    CHECK(ncm_resp_like_ids("{\"code\":301}", ids, 6, &n) == NCM_RESP_BAD_SHAPE && n == 0, "喜欢列表: code 301");
    CHECK(ncm_resp_like_ids("{\"code\":301,\"ids\":[1,2]}", ids, 6, &n) == NCM_RESP_BAD_SHAPE && n == 0,
          "喜欢列表: code 301 即使带着 ids 也不采信");
    CHECK(ncm_resp_like_ids("{\"code\":200,\"ids\":null}", ids, 6, &n) == NCM_RESP_BAD_SHAPE, "喜欢列表: ids 为空");
    CHECK(ncm_resp_like_ids("nope", ids, 6, &n) == NCM_RESP_BAD_JSON, "喜欢列表: 坏 JSON");
    CHECK(ncm_resp_like_ids(NULL, ids, 6, &n) == NCM_RESP_BAD_JSON, "喜欢列表: NULL");
    CHECK(ncm_resp_like_ids("{}", NULL, 6, &n) == NCM_RESP_BAD_JSON, "喜欢列表: 输出指针为空");
}

static void test_m3_shape(void)
{
    char out[256];
    const char *j = "{\"a\":1,\"b\":\"SECRETWORD\",\"c\":[10,20],\"d\":{\"e\":true,\"f\":null},\"g\":[{\"h\":5}]}";
    size_t n = ncm_resp_shape(j, 0, out, sizeof(out));
    CHECK(n == strlen(out) && n < sizeof(out), "形态: 返回写入长度");
    CHECK_STR(out, "{a:n,b:s10,c:[2 x n],d:{},g:[1 x {}]}", "形态(不展开: 只看第一层的类型, 数组带第一个元素的类型)");
    ncm_resp_shape(j, 1, out, sizeof(out));
    CHECK_STR(out, "{a:n,b:s10,c:[2 x n],d:{e:b,f:null},g:[1 x {}]}", "形态(展开 1 层): 对象的字段名; 数组只带第一个元素的类型");
    ncm_resp_shape(j, 3, out, sizeof(out));
    CHECK_STR(out, "{a:n,b:s10,c:[2 x n],d:{e:b,f:null},g:[1 x {h:n}]}", "形态(展开 3 层): 再往下的数组只看第一个元素");
    CHECK(strstr(out, "SECRETWORD") == NULL, "形态: 不出现字符串的值");
    ncm_resp_shape("[1,\"x\",null]", 2, out, sizeof(out));
    CHECK_STR(out, "[3 x n]", "形态: 顶层是数组");
    /* 展开更深: 对象的字段名和空数组也看得见 */
    ncm_resp_shape(j, 2, out, sizeof(out));
    CHECK_STR(out, "{a:n,b:s10,c:[2 x n],d:{e:b,f:null},g:[1 x {h:n}]}", "形态(展开 2 层)");
    ncm_resp_shape("{\"z\":[]}", 2, out, sizeof(out));
    CHECK_STR(out, "{z:[0]}", "形态: 空数组");
    /* 字段很多: 只列前 24 个 */
    char big[1200], keys[900] = "";
    for (int i = 0; i < 30; i++) {
        char one[32];
        snprintf(one, sizeof(one), "%s\"k%d\":%d", i ? "," : "", i, i);
        strcat(keys, one);
    }
    snprintf(big, sizeof(big), "{%s}", keys);
    ncm_resp_shape(big, 0, out, sizeof(out));
    CHECK(strstr(out, "k23:n,…") != NULL && strstr(out, "k24") == NULL, "形态: 字段多于 24 个只列 24 个");
    /* 放不下: 截断但不越界, 结尾有 0 */
    char tiny[16];
    n = ncm_resp_shape(j, 4, tiny, sizeof(tiny));
    CHECK(n < sizeof(tiny) && strlen(tiny) == n, "形态: 容量很小也不越界");
    ncm_resp_shape("nope", 2, out, sizeof(out));
    CHECK_STR(out, "<not json>", "形态: 不是 JSON");
    CHECK(ncm_resp_shape(NULL, 2, out, sizeof(out)) > 0, "形态: NULL 不崩");
    CHECK(ncm_resp_shape(j, 2, NULL, 16) == 0 && ncm_resp_shape(j, 2, out, 0) == 0, "形态: 输出为空 / 容量 0");
}

/* ==================== 账号信息 ==================== */
static void test_account(void)
{
    ncm_account_resp_t a;

    CHECK(ncm_resp_account(
              "{\"account\":{\"id\":32953014,\"userName\":\"x\"},\"code\":200,"
              "\"profile\":{\"userId\":32953014,\"nickname\":\"小明\",\"avatarUrl\":\"http://x/y.jpg\"}}",
              &a) == 0, "已登录: 解析成功");
    CHECK(a.logged_in == true && a.code == 200, "已登录: logged_in, code 200");
    CHECK(a.uid == 32953014ULL, "已登录: uid 取 profile.userId");
    CHECK_STR(a.nickname, "小明", "已登录: 昵称");

    /* 未登录的实测形态: code 仍是 200, account / profile 都是 null */
    CHECK(ncm_resp_account("{\"account\":null,\"code\":200,\"profile\":null}", &a) == 0,
          "未登录: 解析成功");
    CHECK(a.logged_in == false, "未登录: logged_in 为假");
    CHECK(a.uid == 0 && a.nickname[0] == 0, "未登录: uid 0, 昵称空");
    CHECK(a.code == 200, "未登录的实测形态: code 回填为 200(所以不能只看 code)");

    CHECK(ncm_resp_account("{\"code\":301,\"message\":\"需要登录\"}", &a) == 0 &&
          a.logged_in == false && a.code == 301, "301: 未登录, code 回填 301");
    CHECK(ncm_resp_account("{\"code\":-462,\"message\":\"请完成验证操作\"}", &a) == 0 &&
          a.logged_in == false && a.code == -462, "负数(风控): 未登录, code 回填负数");
    CHECK(ncm_resp_account("{\"code\":301,\"profile\":{\"userId\":9,\"nickname\":\"x\"}}", &a) == 0 &&
          a.logged_in == false && a.uid == 0 && a.nickname[0] == 0,
          "301 即使带着 profile: 未登录, 字段不填");
    CHECK(ncm_resp_account("{\"code\":200,\"profile\":\"x\"}", &a) == 0 && a.logged_in == false,
          "profile 不是对象: 未登录");
    CHECK(ncm_resp_account("{\"code\":200,\"account\":{\"id\":5}}", &a) == 0 &&
          a.logged_in == false, "只有 account 没有 profile: 未登录");

    /* userId 缺失时取 account.id; 昵称缺失时为空 */
    CHECK(ncm_resp_account("{\"code\":200,\"account\":{\"id\":42},\"profile\":{\"nickname\":\"n\"}}",
                           &a) == 0 && a.logged_in == true && a.uid == 42,
          "userId 缺失: 取 account.id");
    CHECK(ncm_resp_account("{\"code\":200,\"profile\":{}}", &a) == 0 && a.logged_in == true &&
          a.uid == 0 && a.nickname[0] == 0, "昵称与 uid 都缺失: 已登录, 字段为空");
    CHECK(ncm_resp_account("{\"code\":\"200\",\"profile\":{\"userId\":7,\"nickname\":\"s\"}}", &a) == 0 &&
          a.logged_in == true && a.uid == 7, "字符串型 code: 认");
    CHECK(ncm_resp_account("{\"code\":200,\"profile\":{\"userId\":3000000000,\"nickname\":\"big\"}}",
                           &a) == 0 && a.uid == 3000000000ULL, "uid 超过 2^31: 不被截成 int");

    CHECK(ncm_resp_account("nope", &a) == -1, "坏 JSON: -1");
    CHECK(ncm_resp_account(NULL, &a) == -1, "NULL: -1");
    CHECK(ncm_resp_account("{\"code\":200}", NULL) == -1, "输出指针为空: -1");

    /* 昵称按字符边界截断。"A" + 40 个汉字(121 字节)放不进 64 字节 → "A" + 20 个汉字 = 61 字节。
     * 特意让 ASCII 占 1 字节: 截断点落在字符中间(63), 不回退就会留 2 个残字节 */
    char big[256];
    char *p = big;
    p += sprintf(p, "{\"code\":200,\"profile\":{\"nickname\":\"A");
    for (int i = 0; i < 40; i++) p += sprintf(p, "测");
    p += sprintf(p, "\"}}");
    CHECK(ncm_resp_account(big, &a) == 0 && a.logged_in == true, "长昵称: 解析成功");
    size_t n = strlen(a.nickname);
    CHECK(n == 61, "长昵称: 截到 61 字节(A + 20 个汉字)");
    CHECK(n < sizeof(a.nickname) && (n - 1) % 3 == 0, "长昵称: 没有残缺的字符");
    bool all_c = (a.nickname[0] == 'A');
    for (size_t i = 1; i + 2 < n; i += 3) {
        if ((unsigned char)a.nickname[i] != 0xE6 || (unsigned char)a.nickname[i + 1] != 0xB5 ||
            (unsigned char)a.nickname[i + 2] != 0x8B) all_c = false;
    }
    CHECK(all_c, "长昵称: 每个都是完整的汉字(测 = E6 B5 8B)");

    /* emoji(4 字节)同理: "AB" + 30 个 emoji = 122 字节 → 62 字节 = "AB" + 15 个 */
    p = big;
    p += sprintf(p, "{\"code\":200,\"profile\":{\"nickname\":\"AB");
    for (int i = 0; i < 30; i++) p += sprintf(p, "\xF0\x9F\x98\x80");
    p += sprintf(p, "\"}}");
    CHECK(ncm_resp_account(big, &a) == 0 && strlen(a.nickname) == 62 &&
          ((unsigned char)a.nickname[2]) == 0xF0 && ((unsigned char)a.nickname[58]) == 0xF0,
          "emoji 昵称: 截在字符边界(AB + 15 个)");

    /* 恰好放得下(63 字节): "AB" + 61 字节 ASCII... 用 63 个 ASCII 验证不截 */
    p = big;
    p += sprintf(p, "{\"code\":200,\"profile\":{\"nickname\":\"");
    for (int i = 0; i < 63; i++) *p++ = (char)('a' + i % 26);
    p += sprintf(p, "\"}}");
    CHECK(ncm_resp_account(big, &a) == 0 && strlen(a.nickname) == 63, "恰好 63 字节: 完整保留");
    p = big;
    p += sprintf(p, "{\"code\":200,\"profile\":{\"nickname\":\"");
    for (int i = 0; i < 64; i++) *p++ = 'a';
    p += sprintf(p, "\"}}");
    CHECK(ncm_resp_account(big, &a) == 0 && strlen(a.nickname) == 63, "64 字节: 截到 63");
}

/* ==================== 入口 ==================== */

static void test_request_rules(void)
{
    char buf[64];

    /* 表单编码 */
    ncm_resp_url_encode(buf, sizeof(buf), "abcXYZ-_.~019");
    CHECK(strcmp(buf, "abcXYZ-_.~019") == 0, "表单编码: 未保留字符原样");
    ncm_resp_url_encode(buf, sizeof(buf), "a b+c/d");
    CHECK(strcmp(buf, "a%20b%2Bc%2Fd") == 0, "表单编码: 其余 %XX");
    ncm_resp_url_encode(buf, sizeof(buf), "\xE4\xBD\xA0");
    CHECK(strcmp(buf, "%E4%BD%A0") == 0, "表单编码: 多字节按字节编");
    ncm_resp_url_encode(buf, 5, "abcdef");
    CHECK(strlen(buf) <= 4, "表单编码: 放不下就截断, 以 0 结尾");
    ncm_resp_url_encode(buf, sizeof(buf), "");
    CHECK(buf[0] == 0, "表单编码: 空串");
    ncm_resp_url_encode(buf, sizeof(buf), NULL);
    CHECK(buf[0] == 0, "表单编码: NULL 当空串");
    ncm_resp_url_encode(NULL, 8, "x");
    ncm_resp_url_encode(buf, 0, "x");

    /* __csrf */
    CHECK(ncm_resp_csrf_token("__csrf=abc123; MUSIC_U=x", buf, sizeof(buf)) && strcmp(buf, "abc123") == 0,
          "__csrf: 十六进制才认");
    CHECK(!ncm_resp_csrf_token("__csrf=zzz; a=b", buf, sizeof(buf)) && buf[0] == 0, "__csrf: 不是十六进制 → 空");
    CHECK(!ncm_resp_csrf_token("MUSIC_U=x", buf, sizeof(buf)) && buf[0] == 0, "__csrf: 罐里没有 → 空");
    CHECK(!ncm_resp_csrf_token(NULL, buf, sizeof(buf)) && buf[0] == 0, "__csrf: 空罐");
    CHECK(ncm_resp_csrf_token("__csrf=ABCDEF0123", buf, 5) == false && buf[0] == 0, "__csrf: 放不下 → 不给半截");

    /* 顶层 code */
    CHECK(ncm_resp_code("{\"code\":200}", -1) == 200 && ncm_resp_code("{\"code\":301}", -1) == 301, "code: 取到");
    CHECK(ncm_resp_code("{\"x\":1}", -1) == -1 && ncm_resp_code("nope", -1) == -1 && ncm_resp_code(NULL, -1) == -1,
          "code: 没有 / 不是 JSON / NULL → 默认值");
    CHECK(ncm_resp_code("{\"code\":\"200\"}", -1) == -1, "code: 字符串形态的 code 不算数");

    /* 域名选择 */
    CHECK(ncm_resp_host_choose(20, 15) == 0, "域名: 首选不慢就不动");
    CHECK(ncm_resp_host_choose(-1, 15) == 1, "域名: 首选连不上 → 另一个");
    CHECK(ncm_resp_host_choose(-1, -1) == 0, "域名: 都连不上 → 回首选");
    CHECK(ncm_resp_host_choose(2300, 16) == 1, "域名: 首选慢、另一个明显快 → 另一个");
    CHECK(ncm_resp_host_choose(2300, 900) == 0, "域名: 首选慢、但另一个没有明显更快 → 不动");
    CHECK(ncm_resp_host_choose(2300, -1) == 0, "域名: 首选慢、另一个连不上 → 不动");
    CHECK(ncm_resp_host_choose(1000, 1) == 0, "域名: 刚好到门限不算慢");

    /* 每批取多少首 */
    CHECK(ncm_resp_batch_size(0, 999) == 25, "批次: 第一批 25");
    CHECK(ncm_resp_batch_size(25, 100) == 150 && ncm_resp_batch_size(25, 300) == 150, "批次: ≥100 KB/s 取 150");
    CHECK(ncm_resp_batch_size(25, 30) == 50 && ncm_resp_batch_size(25, 99) == 50, "批次: 30 ~ 99 取 50");
    CHECK(ncm_resp_batch_size(25, 29) == 25 && ncm_resp_batch_size(25, 0) == 25, "批次: 更慢取 25");
}


/* ==================== 每日推荐歌曲 / 歌词(2026-11-30) ==================== */
static void test_daily_songs(void)
{
    ncm_song_info_t out[4];
    size_t n = 0, skipped = 99;
    const char *ok = "{\"code\":200,\"data\":{\"dailySongs\":["
                     "{\"id\":1001,\"name\":\"测试歌曲甲\",\"ar\":[{\"id\":7,\"name\":\"歌手A\"}],\"dt\":123456,\"fee\":1},"
                     "{\"id\":1002,\"name\":\"Test B\",\"artists\":[{\"id\":8,\"name\":\"Someone\"}],\"dt\":0,"
                     "\"fee\":0,\"alia\":[\"别名\"]},{\"name\":\"没有 id\"}],\"recommendSongs\":[{\"id\":2001}]}}";
    /* 形态照 2026-11-30 板上探测: data.dailySongs[] 每首与歌曲详情的 songs[] 相同, 没有 privileges[] */
    CHECK(ncm_resp_daily_songs(ok, out, 4, &n, &skipped) == NCM_RESP_OK, "每日推荐: 解析成功");
    CHECK(n == 2 && skipped == 1, "两首有 id 的 + 一首没有 id 的计入 skipped");
    CHECK(out[0].id == 1001 && out[1].id == 1002, "按顺序");
    CHECK_STR(out[0].name, "测试歌曲甲", "歌名");
    CHECK_STR(out[0].artist, "歌手A", "ar[0].name");
    CHECK(out[0].duration_ms == 123456 && out[0].fee == 1, "时长与 fee");
    CHECK_STR(out[1].artist, "Someone", "老形态 artists[] 也认");
    CHECK(out[1].duration_ms == 0 && out[1].fee == 0, "没有 dt");
    CHECK(!out[0].priv_known && !out[1].priv_known, "每日推荐不带可播性: priv_known 为假");
    CHECK(ncm_resp_daily_songs("{\"code\":200,\"data\":{\"dailySongs\":[]}}", out, 4, &n, &skipped) == NCM_RESP_OK && n == 0,
          "空数组");
    CHECK(ncm_resp_daily_songs("{\"code\":301,\"data\":{}}", out, 4, &n, &skipped) == NCM_RESP_BAD_SHAPE, "code 301");
    CHECK(ncm_resp_daily_songs("{\"code\":200,\"dailySongs\":[]}", out, 4, &n, &skipped) == NCM_RESP_BAD_SHAPE,
          "数组不在 data 下");
    CHECK(ncm_resp_daily_songs("not json", out, 4, &n, &skipped) == NCM_RESP_BAD_JSON, "坏 JSON");
    n = 0; skipped = 0;
    CHECK(ncm_resp_daily_songs(ok, out, 1, &n, &skipped) == NCM_RESP_OK && n == 1 && skipped == 2, "放不下: 数出来但不输出");
    /* 歌曲详情那条路没有被改坏: privileges 仍然生效 */
    const char *detail = "{\"code\":200,\"songs\":[{\"id\":5,\"name\":\"S\",\"ar\":[],\"dt\":1}],"
                         "\"privileges\":[{\"id\":5,\"st\":0,\"pl\":128000}]}";
    CHECK(ncm_resp_songs_detail(detail, out, 4, &n, &skipped) == NCM_RESP_OK && n == 1 && out[0].priv_known && out[0].playable,
          "歌曲详情: 可播性照旧");
}

static void test_lyric(void)
{
    ncm_lyric_resp_t r;
    const char *ok = "{\"sgc\":false,\"sfy\":false,\"qfy\":false,\"lrc\":{\"version\":1,\"lyric\":\"[00:01.00]第一句\\n\"},"
                     "\"klyric\":{\"version\":0,\"lyric\":\"\"},\"tlyric\":{\"version\":1,\"lyric\":\"[00:01.00]Line one\\n\"},\"code\":200}";
    CHECK(ncm_resp_lyric(ok, &r) == NCM_RESP_OK && r.has_lyric && !r.no_lyric, "歌词: 有正文");
    CHECK(r.lrc != NULL && strcmp(r.lrc, "[00:01.00]第一句\n") == 0, "原文原样");
    CHECK(r.trans != NULL && strcmp(r.trans, "[00:01.00]Line one\n") == 0, "外文翻译单独给");
    ncm_lyric_resp_free(&r);
    CHECK(r.lrc == NULL && r.trans == NULL && !r.has_lyric, "释放后清空");
    CHECK(ncm_resp_lyric("{\"code\":200,\"nolyric\":true,\"lrc\":{\"version\":0,\"lyric\":\"\"}}", &r) == NCM_RESP_OK &&
          r.no_lyric && !r.has_lyric && r.lrc == NULL, "纯音乐: nolyric");
    ncm_lyric_resp_free(&r);
    CHECK(ncm_resp_lyric("{\"code\":200,\"uncollected\":true}", &r) == NCM_RESP_OK && r.no_lyric, "uncollected 也算没有");
    ncm_lyric_resp_free(&r);
    CHECK(ncm_resp_lyric("{\"code\":200,\"lrc\":{\"lyric\":\"\"}}", &r) == NCM_RESP_OK && r.no_lyric && r.trans == NULL,
          "正文是空串: 当没有歌词, 翻译缺失不报错");
    ncm_lyric_resp_free(&r);
    CHECK(ncm_resp_lyric("{\"code\":301,\"lrc\":{\"lyric\":\"x\"}}", &r) == NCM_RESP_BAD_SHAPE && r.lrc == NULL,
          "code 301: 失败且不留分配");
    CHECK(ncm_resp_lyric("{bad", &r) == NCM_RESP_BAD_JSON, "坏 JSON");
    ncm_lyric_resp_free(NULL);                           /* 可空 */

    ncm_lyric_line_t ln[12];
    size_t n = 0;
    bool timed = true;
    const char *lrc = "[ti:测试]\r\n[ar:某人]\r\n[offset:0]\r\n[00:01.00]第一句\r\n[00:03.50]  第二句  \r\n[00:07]第三句\r\n"
                      "[00:10.00]\r\n[00:12.25][00:20.00]重复句\r\n";
    CHECK(ncm_resp_lrc_parse(lrc, ln, 12, &n, &timed) == NCM_RESP_OK && timed && n == 5, "带时间戳: 5 行(元数据与只有时间的行丢掉)");
    CHECK(n == 5 && ln[0].time_ms == 1000 && ln[1].time_ms == 3500 && ln[2].time_ms == 7000, "时间: 毫秒 / 厘秒 / 没有小数");
    CHECK(n == 5 && strcmp(ln[1].text, "第二句") == 0, "去掉首尾空白");
    CHECK(n == 5 && ln[3].time_ms == 12250 && ln[4].time_ms == 20000 && strcmp(ln[3].text, "重复句") == 0 &&
          strcmp(ln[4].text, "重复句") == 0, "一行两个时间标签: 拆成两行");
    CHECK(ncm_resp_lrc_parse("[offset:+500]\n[00:01.00]甲\n", ln, 12, &n, &timed) == NCM_RESP_OK && n == 1 && ln[0].time_ms == 1500,
          "offset 为正: 提前");
    CHECK(ncm_resp_lrc_parse("[offset:-2000]\n[00:01.00]甲\n", ln, 12, &n, &timed) == NCM_RESP_OK && n == 1 && ln[0].time_ms == 0,
          "offset 为负: 不早于 0");
    CHECK(ncm_resp_lrc_parse("[00:05.00]后\n[00:01.00]先\n[00:05.00]后二\n", ln, 12, &n, &timed) == NCM_RESP_OK && n == 3 &&
          strcmp(ln[0].text, "先") == 0 && strcmp(ln[1].text, "后") == 0 && strcmp(ln[2].text, "后二") == 0,
          "乱序: 按时间排, 同一时刻保持先后");
    CHECK(ncm_resp_lrc_parse("[00:01:50]冒号厘秒\n[00:02.345]三位小数\n[00:03.5]一位小数\n", ln, 12, &n, &timed) == NCM_RESP_OK &&
          n == 3 && ln[0].time_ms == 1500 && ln[1].time_ms == 2345 && ln[2].time_ms == 3500, "三种小数写法");
    CHECK(ncm_resp_lrc_parse("第一行\n\n   \n 第二行 \t\n", ln, 12, &n, &timed) == NCM_RESP_OK && !timed && n == 2 &&
          ln[0].time_ms == 0 && strcmp(ln[0].text, "第一行") == 0 && strcmp(ln[1].text, "第二行") == 0,
          "没有时间戳: 每个文字行算一行, 空白行丢掉");
    CHECK(ncm_resp_lrc_parse("开场白\n[00:01.00]正文\n", ln, 12, &n, &timed) == NCM_RESP_OK && timed && n == 1 &&
          strcmp(ln[0].text, "正文") == 0, "混合: 只认有时间戳的行");
    CHECK(ncm_resp_lrc_parse("[00:99.99]超过一分钟也按数学算\n", ln, 12, &n, &timed) == NCM_RESP_OK && n == 1 && ln[0].time_ms == 99990,
          "秒数不校验");
    CHECK(ncm_resp_lrc_parse("[xx:yy.zz]看着像元数据的一行\n", ln, 12, &n, &timed) == NCM_RESP_OK && !timed && n == 0,
          "\"[名字:值]\" 形态的行当元数据丢掉");
    CHECK(ncm_resp_lrc_parse("[00:01.00]正文\n[开头]不是时间标签也不是元数据\n", ln, 12, &n, &timed) == NCM_RESP_OK && timed && n == 1,
          "带时间戳的文件里, 认不出的方括号行也丢");
    CHECK(ncm_resp_lrc_parse("", ln, 12, &n, &timed) == NCM_RESP_OK && n == 0, "空串");
    CHECK(ncm_resp_lrc_parse(NULL, ln, 12, &n, &timed) == NCM_RESP_OK && n == 0, "NULL");
    n = 99;
    CHECK(ncm_resp_lrc_parse("[00:01.00]一\n[00:02.00]二\n[00:03.00]三\n", ln, 2, &n, &timed) == NCM_RESP_OK && n == 2, "放不下: 多的丢掉");
    /* 超长的一行: 按字符边界截断, 不留下半个字 */
    char longlrc[600];
    snprintf(longlrc, sizeof(longlrc), "[00:01.00]%s", "很长的一句歌词被重复了很多次用来测试截断是不是按字符边界进行的不会把一个汉字切成两半"
              "很长的一句歌词被重复了很多次用来测试截断是不是按字符边界进行的不会把一个汉字切成两半");
    CHECK(ncm_resp_lrc_parse(longlrc, ln, 12, &n, &timed) == NCM_RESP_OK && n == 1 && strlen(ln[0].text) < sizeof(ln[0].text) &&
          strlen(ln[0].text) % 3 == 0, "超长的行: 截断在字符边界上(全是 3 字节的汉字)");
    CHECK(ncm_resp_lrc_parse("[00:01.00]甲", ln, 12, &n, &timed) == NCM_RESP_OK && n == 1, "最后一行没有换行");
}

int main(void)
{
    int n = 0;
    printf("test_ncm_resp:\n");
    printf("  unikey\n");        test_unikey();        n++;
    printf("  扫码状态返回码\n");  test_poll_codes();    n++;
    printf("  扫码成功的 cookie\n"); test_poll_cookie(); n++;
    printf("  风控返回码与说明\n");   test_poll_verify();  n++;
    printf("  账号信息\n");        test_account();       n++;
    printf("  M3 歌单\n");         test_m3_playlist();   n++;
    printf("  M3 歌曲详情\n");     test_m3_songs();      n++;
    printf("  M3 播放地址\n");     test_m3_song_url();   n++;
    printf("  M3 JSON 形态\n");    test_m3_shape();      n++;
    printf("  M3 喜欢列表\n");      test_m3_like_ids();   n++;
    printf("  请求侧的小规则\n");  test_request_rules(); n++;
    printf("  每日推荐歌曲\n");    test_daily_songs();   n++;
    printf("  歌词\n");            test_lyric();         n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
