/*
 * ncm_resp.c —— 网易云接口响应的解析实现(契约见 include/ncm_resp.h)
 *
 * 自己写的代码, 只依赖 cJSON(MIT, espressif/cjson 托管组件)。
 */
#include "ncm_resp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

/* 响应里的 code: 实测是数字; 社区实现里也见过字符串("200"), 两种都认 */
static bool get_code(const cJSON *root, int *out)
{
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (cJSON_IsNumber(c)) {
        double d = c->valuedouble;
        if (!(d >= INT32_MIN && d <= INT32_MAX)) return false;    /* 越界的数不强转(未定义行为) */
        *out = (int)d;
        return true;
    }
    if (cJSON_IsString(c) && c->valuestring != NULL) {
        char *end = NULL;
        long v = strtol(c->valuestring, &end, 10);
        if (end == c->valuestring || *end != 0 || v < INT32_MIN || v > INT32_MAX) return false;
        *out = (int)v;
        return true;
    }
    return false;
}

/* 按字符边界截断到 cap-1 字节: 不切断多字节字符 */
static void copy_utf8(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;   /* 退到第一个被丢掉的字符的起点 */
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

int ncm_resp_unikey(const char *json, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return -1;
    out[0] = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return -1;

    int rc = -1;
    int code = 0;
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(root, "unikey");
    if (get_code(root, &code) && code == 200 && cJSON_IsString(k) && k->valuestring != NULL) {
        size_t n = strlen(k->valuestring);
        bool ok = n > 0 && n < cap;
        for (size_t i = 0; ok && i < n; i++) {
            unsigned char ch = (unsigned char)k->valuestring[i];
            if (ch <= 0x20 || ch >= 0x7F) ok = false;
        }
        if (ok) {
            memcpy(out, k->valuestring, n + 1);
            rc = 0;
        }
    }
    cJSON_Delete(root);
    return rc;
}

/* 清掉 cookie 值(经 volatile 逐字节写, 防止被优化掉) */
static void wipe(char *p, size_t n)
{
    volatile char *v = p;
    while (n--) *v++ = 0;
}

/* ==================== cookie 罐("名=值; 名=值; …") ==================== */

/* cookie 的值之后要原样拼进 HTTP 请求头。只拦真正会破坏请求头的: 回车、换行、空字符
 * (截断 / 注入)和分号(罐里的分隔符); 空格、制表符、0x7F、非 ASCII 一律照收 —— 浏览器对
 * cookie 值也是原样带回的。2026-11-28 实测: 这里原先连空格也拒, 结果授权成功下发的 12 个
 * cookie 有 9 个被丢掉(包括关键的 MUSIC_R_U), 后面的"登录刷新"等于空手去要 */
static bool bytes_ok(const char *s, size_t n)
{
    if (n == 0) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\r' || ch == '\n' || ch == '\0' || ch == ';') return false;
    }
    return true;
}

/* cookie 的名字: 只收 RFC 6265 的 token 字符 */
static bool name_ok(const char *s, size_t n)
{
    if (n == 0) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || strchr("!#$%&'*+-.^_`|~", ch) != NULL;
        if (!ok) return false;
    }
    return true;
}

/* 解析一条 Set-Cookie 的值("name=value; Path=/; …")的第一对。后面的属性(Path、Domain…)
 * 以第一个分号为界丢掉 */
static bool pair_parse(const char *header, const char **name, size_t *name_len,
                       const char **value, size_t *value_len)
{
    const char *p = header;
    while (*p == ' ' || *p == '\t') p++;
    const char *eq = strchr(p, '=');
    const char *semi = strchr(p, ';');
    if (eq == NULL || (semi != NULL && semi < eq)) return false;
    *name = p;
    *name_len = (size_t)(eq - p);
    const char *v = eq + 1;
    const char *e = strchr(v, ';');
    *value = v;
    *value_len = (e != NULL) ? (size_t)(e - v) : strlen(v);
    return name_ok(*name, *name_len) && bytes_ok(*value, *value_len);
}

/* 罐里名为 name 的那一段: 返回它连同前面分隔符所占的长度(没有 = 0) */
static size_t jar_find(const char *jar, const char *name, size_t name_len)
{
    const char *p = jar;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t seg = (semi != NULL) ? (size_t)(semi - p) : strlen(p);
        const char *eq = memchr(p, '=', seg);
        if (eq != NULL && (size_t)(eq - p) == name_len && memcmp(p, name, name_len) == 0) {
            return seg + (p != jar ? 2 : 0);
        }
        if (semi == NULL) break;
        p = semi + 2;
    }
    return 0;
}

bool ncm_resp_cookie_jar_add(char *jar, size_t cap, const char *set_cookie_value)
{
    const char *name, *value;
    size_t nl, vl;
    if (jar == NULL || cap == 0 || set_cookie_value == NULL) return false;
    if (!pair_parse(set_cookie_value, &name, &nl, &value, &vl)) return false;
    size_t used = strlen(jar);
    size_t old = jar_find(jar, name, nl);
    size_t need = nl + 1 + vl + (used != old ? 2 : 0);   /* 名=值, 接在已有内容后面再加 "; " */
    if (used - old + need + 1 > cap) return false;       /* 放不下: 原来那条也留着 */
    if (old != 0) {
        /* 删掉旧的那一段 */
        const char *p = jar;
        while (*p) {
            const char *semi = strchr(p, ';');
            size_t seg = (semi != NULL) ? (size_t)(semi - p) : strlen(p);
            const char *eq = memchr(p, '=', seg);
            if (eq != NULL && (size_t)(eq - p) == nl && memcmp(p, name, nl) == 0) {
                if (p == jar) {
                    memmove(jar, semi != NULL ? semi + 2 : p + seg,
                            strlen(semi != NULL ? semi + 2 : p + seg) + 1);
                } else {
                    memmove((char *)p - 2, semi != NULL ? semi : p + seg,
                            strlen(semi != NULL ? semi : p + seg) + 1);
                }
                break;
            }
            if (semi == NULL) break;
            p = semi + 2;
        }
        used = strlen(jar);
    }
    int w = snprintf(jar + used, cap - used, "%s%.*s=%.*s", used != 0 ? "; " : "",
                     (int)nl, name, (int)vl, value);
    return w > 0 && (size_t)w < cap - used;
}

bool ncm_resp_cookie_jar_get(const char *jar, const char *name, char *out, size_t cap)
{
    if (jar == NULL || name == NULL || out == NULL || cap == 0) return false;
    out[0] = 0;
    size_t name_len = strlen(name);
    const char *p = jar;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t seg = (semi != NULL) ? (size_t)(semi - p) : strlen(p);
        const char *eq = memchr(p, '=', seg);
        if (eq != NULL && (size_t)(eq - p) == name_len && memcmp(p, name, name_len) == 0) {
            size_t vl = seg - name_len - 1;
            if (vl + 1 > cap) return false;
            memcpy(out, eq + 1, vl);
            out[vl] = 0;
            return true;
        }
        if (semi == NULL) break;
        p = semi + 2;
    }
    return false;
}

void ncm_resp_cookie_diag(const char *set_cookie_value, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return;
    out[0] = 0;
    if (set_cookie_value == NULL) return;
    const char *p = set_cookie_value;
    while (*p == ' ' || *p == '\t') p++;
    const char *eq = strchr(p, '=');
    size_t ctl = 0, sp = 0, del = 0, hi = 0;
    const char *v = (eq != NULL) ? eq + 1 : p;
    const char *e = strchr(v, ';');
    size_t vl = (e != NULL) ? (size_t)(e - v) : strlen(v);
    for (size_t i = 0; i < vl; i++) {
        unsigned char ch = (unsigned char)v[i];
        if (ch == '\r' || ch == '\n' || ch == '\0') ctl++;
        else if (ch == ' ' || ch == '\t') sp++;
        else if (ch == 0x7F) del++;
        else if (ch >= 0x80) hi++;
    }
    (void)snprintf(out, cap, "name=%.*s vlen=%u hdr=%u ctl=%u sp=%u del=%u hi=%u",
                   (int)((eq != NULL && eq - p <= 40) ? (size_t)(eq - p) : (size_t)40), p,
                   (unsigned)vl, (unsigned)strlen(set_cookie_value),
                   (unsigned)ctl, (unsigned)sp, (unsigned)del, (unsigned)hi);
}

void ncm_resp_cookie_jar_names(const char *jar, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return;
    out[0] = 0;
    if (jar == NULL) return;
    size_t o = 0;
    const char *p = jar;
    while (*p && o + 40 < cap) {
        const char *semi = strchr(p, ';');
        size_t seg = (semi != NULL) ? (size_t)(semi - p) : strlen(p);
        const char *eq = memchr(p, '=', seg);
        if (eq != NULL) {
            size_t name_len = (size_t)(eq - p);
            size_t show = (name_len < 28) ? name_len : 28;   /* 名字最多显示 28 个字符 */
            o += (size_t)snprintf(out + o, cap - o, "%s%.*s=%u", o != 0 ? "; " : "",
                                  (int)show, p, (unsigned)(seg - name_len - 1));
        }
        if (semi == NULL) break;
        p = semi + 2;
    }
}

ncm_qr_code_t ncm_resp_qr_poll(const char *json, const char *const *set_cookies,
                               int n_cookies, char *out_cookie, size_t cap, int *out_code)
{
    if (out_cookie != NULL && cap > 0) out_cookie[0] = 0;
    if (out_code != NULL) *out_code = 0;

    ncm_qr_code_t res = NCM_QR_OTHER;
    int code = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (get_code(root, &code)) {
        switch (code) {
        case 801: res = NCM_QR_WAIT_SCAN; break;
        case 802: res = NCM_QR_SCANNED;   break;
        case 803: res = NCM_QR_AUTHED;    break;
        case 800: res = NCM_QR_EXPIRED;   break;
        default:
            /* 负数与 8810 / 8821 是风控(要人机验证 / 换登录方式); 其余未知码按"其他" */
            res = (code < 0 || code == 8810 || code == 8821) ? NCM_QR_VERIFY : NCM_QR_OTHER;
            break;
        }
    }
    if (out_code != NULL) *out_code = code;

    if (res == NCM_QR_AUTHED && out_cookie != NULL && cap > 0) {
        /* 登录 cookie 在响应头的 Set-Cookie 里(api-enhanced 的口径)。2026-11-28 用户实测:
         * 新流程的 803 一次下发一组 cookie(MUSIC_R_U / MUSIC_R_T / MUSIC_A_T / NMTID … 共 12 条),
         * 不一定有叫 MUSIC_U 的 —— 所以全部收进罐, 由后面的请求带着它们去问服务器。
         * 收两遍: 先收与登录态有关的几个(罐放不下时至少保住它们), 再收其余 */
        static const char *const keys[] = { "MUSIC_U", "MUSIC_R_U", "MUSIC_R_T", "MUSIC_A", "MUSIC_A_T" };
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < n_cookies; i++) {
                if (set_cookies == NULL || set_cookies[i] == NULL) continue;
                const char *name, *value;
                size_t nl, vl;
                if (!pair_parse(set_cookies[i], &name, &nl, &value, &vl)) continue;
                bool key = false;
                for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
                    if (nl == strlen(keys[k]) && memcmp(name, keys[k], nl) == 0) key = true;
                }
                if (key != (pass == 0)) continue;
                (void)ncm_resp_cookie_jar_add(out_cookie, cap, set_cookies[i]);
            }
        }
        if (out_cookie[0] == 0) wipe(out_cookie, cap);   /* 没收到: 不留半截 */
    }
    cJSON_Delete(root);
    return res;
}

/* 拷一行给人看的文字: 按字符边界截断, 控制字符(换行等)换成空格 —— 它会进日志 */
static void copy_line(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    for (size_t i = 0; i < n; i++) {
        dst[i] = ((unsigned char)src[i] < 0x20) ? ' ' : src[i];
    }
    dst[n] = 0;
}

void ncm_resp_qr_detail(const char *json, ncm_qr_detail_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return;

    const cJSON *m = cJSON_GetObjectItemCaseSensitive(root, "message");
    if (cJSON_IsString(m) && m->valuestring != NULL) {
        copy_line(out->message, sizeof(out->message), m->valuestring);
    }
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "verifyUrl");
    if (!cJSON_IsString(u) || u->valuestring == NULL) {
        u = cJSON_GetObjectItemCaseSensitive(root, "redirectUrl");
    }
    if (cJSON_IsString(u) && u->valuestring != NULL) {
        copy_line(out->url, sizeof(out->url), u->valuestring);
    }
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "verifyType");
    if (cJSON_IsNumber(t) && t->valuedouble >= INT32_MIN && t->valuedouble <= INT32_MAX) {
        out->verify_type = (int)t->valuedouble;
    }
    cJSON_Delete(root);
}

int ncm_resp_account(const char *json, ncm_account_resp_t *out)
{
    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return -1;

    int code = 0;
    (void)get_code(root, &code);
    out->code = code;
    const cJSON *acct = cJSON_GetObjectItemCaseSensitive(root, "account");
    const cJSON *prof = cJSON_GetObjectItemCaseSensitive(root, "profile");
    if (get_code(root, &code) && code == 200 && cJSON_IsObject(prof)) {
        out->logged_in = true;
        const cJSON *uid = cJSON_GetObjectItemCaseSensitive(prof, "userId");
        if (!cJSON_IsNumber(uid) && cJSON_IsObject(acct)) {
            uid = cJSON_GetObjectItemCaseSensitive(acct, "id");
        }
        if (cJSON_IsNumber(uid)) out->uid = (uint64_t)uid->valuedouble;
        const cJSON *nick = cJSON_GetObjectItemCaseSensitive(prof, "nickname");
        if (cJSON_IsString(nick) && nick->valuestring != NULL) {
            copy_utf8(out->nickname, sizeof(out->nickname), nick->valuestring);
        }
    }
    cJSON_Delete(root);
    return 0;
}
