/*
 * ncm_resp.c —— 网易云接口响应的解析实现(契约见 include/ncm_resp.h)
 *
 * 自己写的代码, 只依赖 cJSON(MIT, espressif/cjson 托管组件)。
 */
#include "ncm_resp.h"
#include "cube_util.h"

#include <stdarg.h>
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
        if (out_cookie[0] == 0) cube_wipe(out_cookie, cap);   /* 没收到: 不留半截 */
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
            cube_utf8_copy(out->nickname, sizeof(out->nickname), nick->valuestring);
        }
    }
    cJSON_Delete(root);
    return 0;
}

/* ==================== 小工具: 取整数 ==================== */

/* 无符号 64 位: 数字, 或全是数字的字符串(社区实现里两种都见过) */
static bool json_u64(const cJSON *c, uint64_t *out)
{
    if (cJSON_IsNumber(c)) {
        if (c->valuedouble < 0) return false;
        *out = (uint64_t)c->valuedouble;
        return true;
    }
    if (cJSON_IsString(c) && c->valuestring != NULL && c->valuestring[0] >= '0' && c->valuestring[0] <= '9') {
        char *end = NULL;
        unsigned long long v = strtoull(c->valuestring, &end, 10);
        if (end == NULL || *end != 0) return false;
        *out = (uint64_t)v;
        return true;
    }
    return false;
}

/* 有符号 32 位: 数字或数字串 */
static bool json_i32(const cJSON *c, int32_t *out)
{
    if (cJSON_IsNumber(c)) {
        double d = c->valuedouble;
        if (!(d >= INT32_MIN && d <= INT32_MAX)) return false;
        *out = (int32_t)d;
        return true;
    }
    if (cJSON_IsString(c) && c->valuestring != NULL) {
        char *end = NULL;
        long v = strtol(c->valuestring, &end, 10);
        if (end == c->valuestring || *end != 0 || v < INT32_MIN || v > INT32_MAX) return false;
        *out = (int32_t)v;
        return true;
    }
    return false;
}

/* ==================== 歌单 ==================== */

static bool ends_with(const char *s, const char *tail)
{
    size_t ls = strlen(s), lt = strlen(tail);
    return ls >= lt && memcmp(s + ls - lt, tail, lt) == 0;
}

int ncm_resp_liked_playlist(const char *json, ncm_playlist_t *out)
{
    if (out == NULL) return NCM_RESP_BAD_JSON;
    memset(out, 0, sizeof(*out));
    out->special_type = -1;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "playlist");
    if (get_code(root, &code) && code == 200 && cJSON_IsArray(list)) {
        const cJSON *pick = NULL;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, list) {                    /* ① specialType == 5 */
            int32_t st = -1;
            if (json_i32(cJSON_GetObjectItemCaseSensitive(it, "specialType"), &st) && st == 5) {
                pick = it;
                break;
            }
        }
        if (pick == NULL) {                              /* ② 名字以"喜欢的音乐"结尾 */
            cJSON_ArrayForEach(it, list) {
                const cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
                if (cJSON_IsString(nm) && nm->valuestring != NULL && ends_with(nm->valuestring, "喜欢的音乐")) {
                    pick = it;
                    break;
                }
            }
        }
        if (pick == NULL && cJSON_GetArraySize(list) > 0) pick = cJSON_GetArrayItem(list, 0);   /* ③ 第一个 */

        uint64_t id = 0;
        if (pick != NULL && json_u64(cJSON_GetObjectItemCaseSensitive(pick, "id"), &id)) {
            int32_t v = 0;
            out->id = id;
            if (json_i32(cJSON_GetObjectItemCaseSensitive(pick, "trackCount"), &v) && v >= 0) {
                out->track_count = (uint32_t)v;
            }
            v = 0;
            if (json_i32(cJSON_GetObjectItemCaseSensitive(pick, "specialType"), &v)) {
                out->special_type = v;             /* 没有这个字段就保持 -1 */
            }
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(pick, "name");
            if (cJSON_IsString(nm) && nm->valuestring != NULL) {
                copy_line(out->name, sizeof(out->name), nm->valuestring);
            }
            rc = NCM_RESP_OK;
        }
    }
    cJSON_Delete(root);
    return rc;
}

int ncm_resp_like_ids(const char *json, uint64_t *ids, size_t max, size_t *count)
{
    if (ids == NULL || count == NULL) return NCM_RESP_BAD_JSON;
    *count = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "ids");
    if (get_code(root, &code) && code == 200 && cJSON_IsArray(arr)) {
        size_t n = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, arr) {
            uint64_t id = 0;
            if (!json_u64(it, &id)) continue;
            if (n < max) ids[n] = id;
            n++;
        }
        *count = (n < max) ? n : max;
        rc = NCM_RESP_OK;
    }
    cJSON_Delete(root);
    return rc;
}

int ncm_resp_playlist_track_ids(const char *json, uint64_t *ids, size_t max, size_t *count,
                                uint32_t *total)
{
    if (ids == NULL || count == NULL) return NCM_RESP_BAD_JSON;
    *count = 0;
    if (total != NULL) *total = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    const cJSON *pl = cJSON_GetObjectItemCaseSensitive(root, "playlist");
    const cJSON *tids = cJSON_GetObjectItemCaseSensitive(pl, "trackIds");
    if (get_code(root, &code) && code == 200 && cJSON_IsObject(pl) && cJSON_IsArray(tids)) {
        size_t n = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, tids) {
            uint64_t id = 0;
            if (!json_u64(cJSON_GetObjectItemCaseSensitive(it, "id"), &id)) continue;
            if (n < max) ids[n] = id;
            n++;
        }
        *count = (n < max) ? n : max;
        int32_t tc = -1;
        if (json_i32(cJSON_GetObjectItemCaseSensitive(pl, "trackCount"), &tc) && tc >= 0) {
            if (total != NULL) *total = (uint32_t)tc;
        } else if (total != NULL) {
            *total = (uint32_t)n;
        }
        rc = NCM_RESP_OK;
    }
    cJSON_Delete(root);
    return rc;
}

/* 歌曲详情里的第一位歌手: ar[0].name, 没有(老形态)取 artists[0].name */
static void take_artist(const cJSON *song, char *out, size_t cap)
{
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(song, "ar");
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) arr = cJSON_GetObjectItemCaseSensitive(song, "artists");
    const cJSON *first = cJSON_GetArrayItem(arr, 0);
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(first, "name");
    if (cJSON_IsString(nm) && nm->valuestring != NULL) cube_utf8_copy(out, cap, nm->valuestring);
    else out[0] = 0;
}

/* 在 privileges[] 里找同 id 的那一条(先用同下标, 不对再线性找) */
static const cJSON *find_priv(const cJSON *privs, size_t index, const cJSON *songs, uint64_t id)
{
    if (!cJSON_IsArray(privs)) return NULL;
    const cJSON *p = cJSON_GetArrayItem(privs, index);
    uint64_t pid = 0;
    if (p != NULL && json_u64(cJSON_GetObjectItemCaseSensitive(p, "id"), &pid) && pid == id) return p;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, privs) {
        if (json_u64(cJSON_GetObjectItemCaseSensitive(it, "id"), &pid) && pid == id) return it;
    }
    (void)songs;
    return NULL;
}

/* 歌曲数组 → 每首歌的信息。privs 可以是 NULL(每日推荐的响应不带可播性)。放不下的歌数出来但不输出 */
static void songs_from(const cJSON *songs, const cJSON *privs, ncm_song_info_t *out, size_t max,
                       size_t *count, size_t *skipped)
{
    {
        size_t i = 0;
        const cJSON *s = NULL;
        cJSON_ArrayForEach(s, songs) {
            uint64_t id = 0;
            bool has_id = json_u64(cJSON_GetObjectItemCaseSensitive(s, "id"), &id);
            if (*count >= max) {                    /* 放不下: 数出来但不输出 */
                if (skipped != NULL) (*skipped)++;
                i++;
                continue;
            }
            if (!has_id) {
                if (skipped != NULL) (*skipped)++;
                i++;
                continue;
            }
            ncm_song_info_t *o = &out[(*count)++];
            memset(o, 0, sizeof(*o));
            o->id = id;
            o->fee = -1;
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(s, "name");
            if (cJSON_IsString(nm) && nm->valuestring != NULL) cube_utf8_copy(o->name, sizeof(o->name), nm->valuestring);
            take_artist(s, o->artist, sizeof(o->artist));
            uint64_t dt = 0;
            if (json_u64(cJSON_GetObjectItemCaseSensitive(s, "dt"), &dt)) o->duration_ms = (uint32_t)dt;
            int32_t fee = 0;
            if (json_i32(cJSON_GetObjectItemCaseSensitive(s, "fee"), &fee)) o->fee = (int8_t)fee;
            const cJSON *pr = find_priv(privs, i, songs, id);
            if (pr != NULL) {
                int32_t st = 0, pl = 0;
                (void)json_i32(cJSON_GetObjectItemCaseSensitive(pr, "st"), &st);
                (void)json_i32(cJSON_GetObjectItemCaseSensitive(pr, "pl"), &pl);
                o->priv_known = true;
                o->playable = (st == 0 && pl > 0);
            }
            i++;
        }
    }
}

static int songs_response(const char *json, const char *key1, const char *key2, ncm_song_info_t *out,
                          size_t max, size_t *count, size_t *skipped)
{
    if (out == NULL || count == NULL) return NCM_RESP_BAD_JSON;
    *count = 0;
    if (skipped != NULL) *skipped = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    /* 歌曲数组在 key1 下(歌曲详情: 顶层 songs), 或 key1 → key2 下(每日推荐: data.dailySongs) */
    const cJSON *songs = cJSON_GetObjectItemCaseSensitive(root, key1);
    if (key2 != NULL && songs != NULL) songs = cJSON_GetObjectItemCaseSensitive(songs, key2);
    const cJSON *privs = cJSON_GetObjectItemCaseSensitive(root, "privileges");
    if (get_code(root, &code) && code == 200 && cJSON_IsArray(songs)) {
        songs_from(songs, privs, out, max, count, skipped);
        rc = NCM_RESP_OK;
    }
    cJSON_Delete(root);
    return rc;
}

int ncm_resp_songs_detail(const char *json, ncm_song_info_t *out, size_t max, size_t *count,
                          size_t *skipped)
{
    return songs_response(json, "songs", NULL, out, max, count, skipped);
}

int ncm_resp_daily_songs(const char *json, ncm_song_info_t *out, size_t max, size_t *count,
                         size_t *skipped)
{
    return songs_response(json, "data", "dailySongs", out, max, count, skipped);
}

/* ---- 歌词 ---- */
/* 复制一个字符串(malloc; 失败返回 NULL)。不用 strdup: 严格的 C11 下它没有声明 */
static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL) memcpy(p, s, n);
    return p;
}

int ncm_resp_lyric(const char *json, ncm_lyric_resp_t *out)
{
    if (out == NULL) return NCM_RESP_BAD_JSON;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    if (get_code(root, &code) && code == 200) {
        rc = NCM_RESP_OK;
        const cJSON *v = NULL;
        if ((v = cJSON_GetObjectItemCaseSensitive(root, "nolyric")) != NULL && cJSON_IsTrue(v)) out->no_lyric = true;
        if ((v = cJSON_GetObjectItemCaseSensitive(root, "uncollected")) != NULL && cJSON_IsTrue(v)) out->no_lyric = true;
        const cJSON *lrc = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "lrc"), "lyric");
        if (cJSON_IsString(lrc) && lrc->valuestring != NULL && lrc->valuestring[0] != 0) {
            out->lrc = dup_str(lrc->valuestring);
            out->has_lyric = (out->lrc != NULL);
            if (!out->has_lyric) rc = NCM_RESP_BAD_SHAPE;
        } else {
            out->no_lyric = true;                 /* 没给正文也当没有歌词 */
        }
        const cJSON *tr = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "tlyric"), "lyric");
        if (cJSON_IsString(tr) && tr->valuestring != NULL && tr->valuestring[0] != 0) {
            out->trans = dup_str(tr->valuestring);      /* 拿不到翻译不影响歌词 */
        }
    }
    if (rc != NCM_RESP_OK) ncm_lyric_resp_free(out);
    cJSON_Delete(root);
    return rc;
}

void ncm_lyric_resp_free(ncm_lyric_resp_t *out)
{
    if (out == NULL) return;
    free(out->lrc);
    free(out->trans);
    out->lrc = NULL;
    out->trans = NULL;
    out->has_lyric = false;
    out->no_lyric = false;
}

/* 一个时间标签 "[mm:ss]" / "[mm:ss.xx]" / "[mm:ss.xxx]" / "[mm:ss:xx]"(p 指向 '[' 之后) → 毫秒。
 * *end 指向 ']' 之后 */
static bool lrc_time(const char *p, const char *limit, const char **end, uint32_t *ms)
{
    const char *q = p;
    uint32_t mm = 0, ss = 0, frac = 0;
    int fdigits = 0;
    if (q >= limit || *q < '0' || *q > '9') return false;
    while (q < limit && *q >= '0' && *q <= '9') {
        mm = mm * 10 + (uint32_t)(*q - '0');
        q++;
        if (mm > 100000) return false;
    }
    if (q >= limit || *q != ':') return false;
    q++;
    if (q >= limit || *q < '0' || *q > '9') return false;
    while (q < limit && *q >= '0' && *q <= '9') {
        ss = ss * 10 + (uint32_t)(*q - '0');
        q++;
        if (ss > 100000) return false;
    }
    if (q < limit && (*q == '.' || *q == ':')) {
        q++;
        if (q >= limit || *q < '0' || *q > '9') return false;
        while (q < limit && *q >= '0' && *q <= '9') {
            if (fdigits < 3) {
                frac = frac * 10 + (uint32_t)(*q - '0');
                fdigits++;
            }
            q++;
        }
    }
    if (q >= limit || *q != ']') return false;
    q++;
    while (fdigits < 3) {
        frac *= 10;                               /* ".5" → 500, ".25" → 250 */
        fdigits++;
    }
    *ms = (mm * 60 + ss) * 1000 + frac;
    *end = q;
    return true;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

static int parse_i32(const char *p, const char *limit, int32_t *out)
{
    char buf[12];
    size_t n = (size_t)(limit - p);
    if (n == 0 || n >= sizeof(buf)) return 0;
    memcpy(buf, p, n);
    buf[n] = 0;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || *end != 0) return 0;
    *out = (int32_t)v;
    return 1;
}

/* 把 [q, end) 里的文字按字符边界拷进 dst(容量 cap, 含结尾的 0): 放不下就停在上一个完整的字符上;
 * 遇到不合法的字节序列按单个字节原样拷(歌词正文不是以 0 结尾的, 所以不能直接用 cube_utf8_copy) */
static void copy_span(char *dst, size_t cap, const char *q, const char *end)
{
    size_t used = 0;
    while (q < end) {
        size_t len = cube_utf8_seq_len(q, (size_t)(end - q));
        if (len == 0) len = 1;
        if (used + len + 1 > cap) break;
        memcpy(dst + used, q, len);
        used += len;
        q += len;
    }
    dst[used] = 0;
}

#define LRC_UNSTAMPED UINT32_MAX    /* 不带时间标签的文字行: time_ms 放这个记号(有时间标签的行经过下面的上限, 不会等于它) */

int ncm_resp_lrc_parse(const char *lrc, ncm_lyric_line_t *lines, size_t max, size_t *count, bool *timed)
{
    if (count == NULL || timed == NULL || (lines == NULL && max != 0) || (lines != NULL && max == 0)) {
        return NCM_RESP_BAD_JSON;
    }
    *count = 0;
    *timed = false;
    if (lrc == NULL) lrc = "";
    int32_t offset_ms = 0;
    const char *p = lrc;
    while (*p) {
        const char *eol = strchr(p, '\n');
        const char *end = eol != NULL ? eol : p + strlen(p);
        while (end > p && end[-1] == '\r') end--;
        const char *q = p;
        uint32_t times[16];
        size_t nt = 0;
        while (q < end && *q == '[') {
            uint32_t ms = 0;
            const char *ne = NULL;
            if (!lrc_time(q + 1, end, &ne, &ms)) break;
            if (nt < sizeof(times) / sizeof(times[0])) times[nt++] = ms;
            q = ne;
        }
        if (nt == 0) {
            bool meta = false;
            if (q < end && *q == '[') {
                /* 元数据行 "["名字":值"]"(ti / ar / al / by / offset …): 名字是 1 ~ 10 个字母。丢掉; 其中
                 * [offset:±毫秒] 采用(后面还有就以后面的为准)。不是这个形态的方括号按文字算 */
                const char *cl = memchr(q, ']', (size_t)(end - q));
                if (cl != NULL) {
                    const char *c = q + 1;
                    while (c < cl && ((*c | 32) >= 'a' && (*c | 32) <= 'z')) c++;
                    meta = (c > q + 1 && c <= q + 11 && c < cl && *c == ':');
                    if (meta && strncmp(q, "[offset:", 8) == 0) {
                        int32_t v = 0;
                        if (parse_i32(q + 8, cl, &v)) offset_ms = v;
                    }
                }
            }
            if (!meta) {
                /* 不带时间标签的文字行: 先收着, 全文里出现过时间标签的话最后再丢 */
                while (q < end && is_space(*q)) q++;
                while (end > q && is_space(end[-1])) end--;
                if (end > q && *count < max) {
                    ncm_lyric_line_t *o = &lines[(*count)++];
                    memset(o, 0, sizeof(*o));
                    o->time_ms = LRC_UNSTAMPED;
                    copy_span(o->text, sizeof(o->text), q, end);
                }
            }
        } else {
            *timed = true;
            while (q < end && is_space(*q)) q++;
            while (end > q && is_space(end[-1])) end--;
            if (end > q) {
                /* 有文字: 这一行里的每个时间标签各出一行 */
                for (size_t k = 0; k < nt && *count < max; k++) {
                    ncm_lyric_line_t *o = &lines[(*count)++];
                    memset(o, 0, sizeof(*o));
                    int64_t t = (int64_t)times[k] + offset_ms;
                    if (t < 0) t = 0;
                    if (t > (int64_t)LRC_UNSTAMPED - 1) t = (int64_t)LRC_UNSTAMPED - 1;
                    o->time_ms = (uint32_t)t;
                    copy_span(o->text, sizeof(o->text), q, end);
                }
            }
        }
        p = eol != NULL ? eol + 1 : p + strlen(p);
    }
    if (*timed) {
        /* 全文带时间戳: 丢掉那些不带时间标签的文字行, 再按时间稳定排序(同一时刻的几行保持原来的先后) */
        size_t w = 0;
        for (size_t r = 0; r < *count; r++) {
            if (lines[r].time_ms != LRC_UNSTAMPED) lines[w++] = lines[r];
        }
        *count = w;
        for (size_t i = 1; i < *count; i++) {
            ncm_lyric_line_t key = lines[i];
            size_t j = i;
            while (j > 0 && lines[j - 1].time_ms > key.time_ms) {
                lines[j] = lines[j - 1];
                j--;
            }
            lines[j] = key;
        }
    } else {
        for (size_t r = 0; r < *count; r++) lines[r].time_ms = 0;    /* 不带时间戳: 每个文字行算一行 */
    }
    return NCM_RESP_OK;
}

int ncm_resp_song_url(const char *json, ncm_song_url_t *out)
{
    if (out == NULL) return NCM_RESP_BAD_JSON;
    memset(out, 0, sizeof(*out));
    out->code = -1;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) return NCM_RESP_BAD_JSON;

    int rc = NCM_RESP_BAD_SHAPE;
    int code = 0;
    const cJSON *d0 = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "data"), 0);
    if (get_code(root, &code)) {
        if (code == 200 && d0 != NULL) {
            int32_t c = 0;
            (void)json_i32(cJSON_GetObjectItemCaseSensitive(d0, "code"), &c);
            out->code = c;
            const cJSON *url = cJSON_GetObjectItemCaseSensitive(d0, "url");
            const cJSON *br = cJSON_GetObjectItemCaseSensitive(d0, "br");
            const cJSON *sz = cJSON_GetObjectItemCaseSensitive(d0, "size");
            const cJSON *lv = cJSON_GetObjectItemCaseSensitive(d0, "level");
            int32_t b = 0;
            uint64_t z = 0;
            if (json_i32(br, &b) && b >= 0) out->br = b;
            if (json_u64(sz, &z)) out->size = z;
            int32_t ex = 0;
            if (json_i32(cJSON_GetObjectItemCaseSensitive(d0, "expi"), &ex) && ex >= 0) out->expi_s = ex;
            if (cJSON_IsString(lv) && lv->valuestring != NULL) copy_line(out->level, sizeof(out->level), lv->valuestring);
            const cJSON *ty = cJSON_GetObjectItemCaseSensitive(d0, "type");
            if (cJSON_IsString(ty) && ty->valuestring != NULL) copy_line(out->type, sizeof(out->type), ty->valuestring);
            out->trial = !cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(d0, "freeTrialInfo")) &&
                         cJSON_GetObjectItemCaseSensitive(d0, "freeTrialInfo") != NULL;
            if (c == 200 && cJSON_IsString(url) && url->valuestring != NULL && url->valuestring[0] != 0) {
                /* 剥离 query: vuutv 为网页端校验参数, 非 app 客户端携带会被 CDN 403(esp-cube 登录态实测),
                 * 游客剥离亦无害。整条放不下就不给(截断的地址是坏的) */
                const char *q = strchr(url->valuestring, '?');
                size_t n = (q != NULL) ? (size_t)(q - url->valuestring) : strlen(url->valuestring);
                if (n > 0 && n < sizeof(out->url)) {
                    memcpy(out->url, url->valuestring, n);
                    out->url[n] = 0;
                    out->ok = true;
                }
            }
            /* 走到这里就是有效结论: 正常、播不了(code 200 却没地址 / 每首歌的 code 是 404 等)、
             * 或者地址长得不对劲放不下 —— 都不是"看不懂这份响应" */
            rc = NCM_RESP_OK;
        } else {
            out->code = code;
        }
    }
    cJSON_Delete(root);
    return rc;
}

/* ==================== JSON 形态描述(探测 / 排查用) ==================== */

typedef struct {
    char  *p;
    size_t cap;
    size_t len;
} shape_w_t;

static void sw_print(shape_w_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sw_print(shape_w_t *w, const char *fmt, ...)
{
    if (w->len + 1 >= w->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(w->p + w->len, w->cap - w->len, fmt, ap);
    va_end(ap);
    if (n > 0) w->len += (size_t)n;
    if (w->len >= w->cap) w->len = w->cap - 1;
}

/* 一个值在不展开时的记号: 对象 "{}"、数组 "[长度]"、字符串 s+长度、数字 n、真假 b、空 null */
static void shape_tag(const cJSON *v, shape_w_t *w)
{
    if (cJSON_IsObject(v)) sw_print(w, "{}");
    else if (cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v);
        if (n == 0) {
            sw_print(w, "[0]");
        } else {
            sw_print(w, "[%d x ", n);
            shape_tag(cJSON_GetArrayItem(v, 0), w);
            sw_print(w, "]");
        }
    }
    else if (cJSON_IsString(v)) sw_print(w, "s%u", (unsigned)(v->valuestring ? strlen(v->valuestring) : 0));
    else if (cJSON_IsNumber(v)) sw_print(w, "n");
    else if (cJSON_IsBool(v)) sw_print(w, "b");
    else sw_print(w, "null");
}

static void shape_value(const cJSON *v, int depth, shape_w_t *w)
{
    if (w->len + 1 >= w->cap) return;
    if (cJSON_IsObject(v)) {
        sw_print(w, "{");
        int shown = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, v) {
            if (it->string == NULL) continue;
            if (shown >= 24) { sw_print(w, ",…"); break; }
            sw_print(w, "%s%s:", shown ? "," : "", it->string);
            if (depth > 0) shape_value(it, depth - 1, w); else shape_tag(it, w);
            shown++;
        }
        sw_print(w, "}");
    } else if (cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v);
        sw_print(w, "[%d", n);
        if (n > 0) {
            sw_print(w, " x ");
            if (depth > 0) shape_value(cJSON_GetArrayItem(v, 0), depth - 1, w);
            else shape_tag(cJSON_GetArrayItem(v, 0), w);
        }
        sw_print(w, "]");
    } else {
        shape_tag(v, w);
    }
}

size_t ncm_resp_shape(const char *json, int depth, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return 0;
    out[0] = 0;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root == NULL) {
        snprintf(out, cap, "<not json>");
        return strlen(out);
    }
    shape_w_t w = { .p = out, .cap = cap, .len = 0 };
    shape_value(root, depth > 6 ? 6 : depth, &w);
    cJSON_Delete(root);
    return w.len;
}

/* ==================== 请求侧的小规则 ==================== */
void ncm_resp_url_encode(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    size_t o = 0;
    for (; src != NULL && *src && o + 4 < cap; src++) {
        unsigned char ch = (unsigned char)*src;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            dst[o++] = (char)ch;
        } else {
            o += (size_t)snprintf(dst + o, 4, "%%%02X", ch);
        }
    }
    dst[o] = 0;
}

bool ncm_resp_csrf_token(const char *jar, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return false;
    out[0] = 0;
    char v[64];
    if (jar == NULL || !ncm_resp_cookie_jar_get(jar, "__csrf", v, sizeof(v))) return false;
    bool hex = v[0] != 0;
    for (const char *q = v; *q; q++) {
        if (!((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') || (*q >= 'A' && *q <= 'F'))) hex = false;
    }
    if (!hex || strlen(v) >= cap) return false;
    strcpy(out, v);
    return true;
}

int ncm_resp_code(const char *json, int def)
{
    int code = def;
    cJSON *root = cJSON_Parse(json != NULL ? json : "");
    if (root != NULL) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "code");
        if (cJSON_IsNumber(c)) code = (int)c->valuedouble;
        cJSON_Delete(root);
    }
    return code;
}

int ncm_resp_host_choose(int a_ms, int b_ms)
{
    if (a_ms < 0) return (b_ms >= 0) ? 1 : 0;
    if (a_ms > NCM_HOST_SLOW_MS && b_ms >= 0 && b_ms * 4 < a_ms) return 1;
    return 0;
}

size_t ncm_resp_batch_size(size_t loaded, int kbps)
{
    if (loaded == 0) return 25;
    if (kbps >= 100) return 150;
    if (kbps >= 30) return 50;
    return 25;
}
