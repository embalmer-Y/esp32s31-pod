/*
 * ncm_resp.h —— 网易云接口响应的解析(纯 C + cJSON; 宿主可测)
 *
 * 把 JSON 文本(和扫码成功响应里的 Set-Cookie 头)翻成结构化结果。这里不做任何 I/O,
 * 发请求的代码在 app_ncm.c。
 *
 * 口径来源:
 *   - 2026-11-28 电脑匿名直连实测(tools/ncm_probe.py): unikey 响应 {"code":200,"unikey":"…"}
 *     (36 字符); 未扫码的查状态响应 {"code":801,"message":"等待扫码"}; 未登录的账号信息
 *     响应 code 是 200 而 account / profile 都是 null。
 *   - api-enhanced 现行代码: 800 / 801 / 802 / 803 四个返回码; 803 时登录 cookie 来自响应头
 *     的多条 Set-Cookie(它把 res.headers['set-cookie'] 拼进 body)。
 *   - 803 成功响应的真实形态【待验证】: 要等用户扫码后在板上确认(见 docs/开发台账.md)。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NCM_UNIKEY_MAX   64      /* 实测 36 字符, 留余量 */
/* "MUSIC_U=" + 值。原先按社区资料留 320B(值约 130~160 字符); 2026-11-28 用户首次扫码后设备
 * 报"网络出错", 803 响应的真实形态当时无从得知, 为排除"值超出缓冲被整条拒收"放宽到与
 * credstore 单条凭据上限一致(1024, 值最长 1015 字符) */
#define NCM_COOKIE_MAX   1024
#define NCM_NICK_MAX     64      /* 昵称(UTF-8, 超长按字符边界截断) */

/* 登录二维码的内容 = 这个前缀 + unikey(社区通行做法, api-enhanced 的文档同此)。
 * 2026-11-28 电脑上确认这个地址是能打开的网易云登录页; 能不能被 App 的扫码器认出来
 * 【待验证】—— 要等用户用真机扫一次 */
#define NCM_LOGIN_QR_URL "https://music.163.com/login?codekey="

typedef enum {
    NCM_QR_WAIT_SCAN = 0,        /* 801 等待扫码 */
    NCM_QR_SCANNED,              /* 802 已扫码, 等用户在手机上确认 */
    NCM_QR_AUTHED,               /* 803 授权成功 */
    NCM_QR_EXPIRED,              /* 800 二维码已过期 */
    NCM_QR_VERIFY,               /* 风控: 服务器拒绝给这个客户端发登录 cookie, 要求先过人机验证或
                                  * 换登录方式(-462 "请完成验证操作"、8821 等; 详见 ncm_resp_qr_detail) */
    NCM_QR_OTHER,                /* 其他返回码, 原码经 out_code 回传 */
} ncm_qr_code_t;

/* 取二维码 key 的响应。0 = 成功(out 是 NUL 结尾的 key); -1 = 失败(code 不是 200 / 没有
 * unikey / 含非可见 ASCII / 放不进 cap)。key 要原样拼进二维码地址, 所以只收可见 ASCII */
int ncm_resp_unikey(const char *json, char *out, size_t cap);

/* 查扫码状态的响应。set_cookies 是这次响应里每条 Set-Cookie 头的值(没有就传 NULL / 0),
 * 每条形如 "MUSIC_U=…; Max-Age=…; Path=/; Domain=…"。授权成功(803)时把下发的一组 cookie 收进
 * out_cookie, 成一个"cookie 罐"("名=值; 名=值; …", 去掉属性); 一条都没收到时是空串(调用方按失败
 * 处理)。罐放不下时, 与登录态有关的那几对(MUSIC_U / MUSIC_R_U / MUSIC_R_T / MUSIC_A /
 * MUSIC_A_T)优先。out_code 可空: 回传响应里的原始返回码(解析不出来 = 0)。
 * 风控码: 负数(如 -462)和 8810 / 8821 归为 NCM_QR_VERIFY —— 2026-11-28 用户实测, 扫码后
 * weapi 版返回 8821(公开 issue 里记为"需要行为验证码验证") */
ncm_qr_code_t ncm_resp_qr_poll(const char *json, const char *const *set_cookies,
                               int n_cookies, char *out_cookie, size_t cap, int *out_code);

/* ---- cookie 罐("名=值; 名=值; …") ----
 * 2026-11-28 实测: 新流程扫码成功时服务器一次下发一组 cookie(其中与登录态有关的可能不是
 * MUSIC_U, 而是 MUSIC_R_U 之类), 所以登录态不写死成某一对, 而是把服务器给的都带上 */

/* 把一条 Set-Cookie 的值收进罐(去掉属性; 同名覆盖, 放到末尾)。名字不是合法的 cookie 名、
 * 值含回车 / 换行 / 空字符 / 分号、值为空、或罐里放不下, 都不收并返回 false(原来同名的那条
 * 也留着)。值里的空格等照收(浏览器也是原样带回) */
bool ncm_resp_cookie_jar_add(char *jar, size_t cap, const char *set_cookie_value);

/* 从罐里取一对的值(拷到 out); 没有或放不下返回 false */
bool ncm_resp_cookie_jar_get(const char *jar, const char *name, char *out, size_t cap);

/* 罐里各对的名字和值的长度, 给日志看("MUSIC_U=162; NMTID=41")—— 不含值 */
void ncm_resp_cookie_jar_names(const char *jar, char *out, size_t cap);

/* 一条 Set-Cookie 的"体检", 给日志看: 名字、值长度、整条长度、值里回车换行 / 空白 / 0x7F /
 * 非 ASCII 字节的个数 —— 不含值的内容。用来查"为什么某个 cookie 没收进罐" */
void ncm_resp_cookie_diag(const char *set_cookie_value, char *out, size_t cap);

typedef struct {
    char message[96];            /* 服务器给的说明文字(如 "需要行为验证码验证"); 没有则是空串 */
    char url[192];               /* verifyUrl / redirectUrl(验证页或跳转地址); 没有则是空串 */
    int  verify_type;            /* verifyType; 没有则是 0 */
} ncm_qr_detail_t;

/* 查扫码状态被拒时(NCM_QR_VERIFY / NCM_QR_OTHER), 取出服务器给的说明、验证地址、验证类型。
 * 超长的字段按字符边界截断 */
void ncm_resp_qr_detail(const char *json, ncm_qr_detail_t *out);

typedef struct {
    bool     logged_in;
    int      code;                      /* 响应里的 code(没登录时看它: 301 = 未登录, 负数 = 风控…) */
    uint64_t uid;
    char     nickname[NCM_NICK_MAX];
} ncm_account_resp_t;

/* 账号信息接口的响应。0 = 解析成功(*out 有效); -1 = JSON 解析失败。
 * 已登录 = code 200 且 profile 是对象(昵称取 profile.nickname, uid 取 profile.userId,
 * 没有再取 account.id); 其余一律按未登录处理 */
int ncm_resp_account(const char *json, ncm_account_resp_t *out);

#ifdef __cplusplus
}
#endif
