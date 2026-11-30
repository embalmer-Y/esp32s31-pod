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
 *   - 2026-11-28 板上实测(用户扫码): 803 一次下发 12 个 Set-Cookie, 形态有过两种 —— 12 个里有
 *     MUSIC_U(834 字符), 或者没有 MUSIC_U 而是 MUSIC_R_U(162 字符)+ MUSIC_R_T / MUSIC_A_T。
 *   - 歌单、歌曲详情、取播放地址三个接口的形态: 2026-11-28 在已登录的板上探测后定下来
 *     (tools 里没有匿名探测的办法 —— 这三个接口都要登录态), 见 docs/开发台账.md 批次 M3。
 *   - 每日推荐歌曲、歌词两个接口的形态: 2026-11-30 在已登录的板上探测(`ncm probe 7` / `8`)后定下来,
 *     口径照 api-enhanced 的 recommend_songs / lyric(都是 weapi 发法), 见 docs/开发台账.md 批次"界面重新设计"。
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
#define NCM_RESP_OK        0
#define NCM_RESP_BAD_JSON (-1)    /* 不是合法 JSON */
#define NCM_RESP_BAD_SHAPE (-2)   /* 是 JSON, 但不是预期的样子(code 不对、缺字段…) */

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

/* ==================== M3: 歌单 / 歌曲详情 / 播放地址 ==================== */

#define NCM_TITLE_MAX    96      /* 歌名、歌手、歌单名(UTF-8, 超长按字符边界截断) */
#define NCM_URL_MAX      512     /* 剥离 query 之后的播放地址 */

typedef struct {
    uint64_t id;
    char     name[NCM_TITLE_MAX];
    uint32_t track_count;        /* 歌单里的歌曲数(trackCount) */
    int      special_type;       /* 歌单类型: 5 = "喜欢的音乐"那个歌单; 没有这个字段 = -1 */
} ncm_playlist_t;

/* 用户歌单列表的响应 → 找到"喜欢的音乐"歌单。顺序: specialType == 5 的那个 → 名字以
 * "喜欢的音乐"结尾的第一个 → 列表里的第一个。
 * 返回 NCM_RESP_OK / NCM_RESP_BAD_JSON / NCM_RESP_BAD_SHAPE(code 不是 200 或列表为空) */
int ncm_resp_liked_playlist(const char *json, ncm_playlist_t *out);

/* "喜欢的音乐"的歌曲 id 列表(/api/song/like/get, 参数 uid)的响应 → 全部 id(写进 ids, 最多 max 个)。
 * 响应: {"ids":[…],"checkPoint":…,"code":200}。*count = 写入的个数。M3 起这是取 id 的主路径
 * (响应只有几 KB; 歌单列表 + 歌单详情两条路加起来 150KB), 歌单那条路留作兜底 */
int ncm_resp_like_ids(const char *json, uint64_t *ids, size_t max, size_t *count);

/* 歌单详情的响应 → 全部歌曲 id(写进 ids, 最多 max 个)。*count = 写入的个数,
 * *total = 歌单里的歌曲总数(trackCount; 没有这个字段 = 写入的个数)。
 * 歌曲 id 在 playlist.trackIds[].id; 一次请求拿不全的情形【还没遇到过】, total 大于 count 时
 * 调用方按未取完处理 */
int ncm_resp_playlist_track_ids(const char *json, uint64_t *ids, size_t max,
                                size_t *count, uint32_t *total);

typedef struct {
    uint64_t    id;
    char        name[NCM_TITLE_MAX];
    char        artist[NCM_TITLE_MAX];
    uint32_t    duration_ms;     /* dt; 没有 = 0 */
    int8_t      fee;             /* songs[].fee: 0 / 1(VIP) / 4(付费) / 8(非会员可听低音质); 没有 = -1 */
    bool        priv_known;      /* 响应的 privileges[] 里有这首歌 */
    bool        playable;        /* privileges: st == 0 且 pl > 0(只是提示; 能不能播以取地址为准) */
} ncm_song_info_t;

/* 歌曲详情(批量)的响应(songs[] + privileges[], 按 id 对应) → 每首歌的名字、歌手、时长、可播性。
 * 放不下的歌不输出(*skipped 计数; 可空)。返回同上 */
int ncm_resp_songs_detail(const char *json, ncm_song_info_t *out, size_t max,
                          size_t *count, size_t *skipped);

/* 每日推荐歌曲(v3/discovery/recommend/songs; 2026-11-30 板上实测: data.dailySongs[] 30 首, 每首的形态与
 * 歌曲详情的 songs[] 相同, 但不带 privileges[])。可播性不知道(priv_known 为假, 以取地址的结果为准)。
 * 放不下 / 没有 id 的歌计入 *skipped */
int ncm_resp_daily_songs(const char *json, ncm_song_info_t *out, size_t max,
                         size_t *count, size_t *skipped);

/* ---- 歌词(song/lyric; 2026-11-30 板上实测: lrc.lyric 是带时间戳的原文, tlyric.lyric 是外文翻译, 纯音乐时
 *      nolyric / uncollected 为真) ---- */
#define NCM_LYRIC_LINES_MAX 300       /* 一首歌最多收多少行(带时间戳的一句算一行) */
#define NCM_LYRIC_TEXT_MAX  128       /* 一行歌词的容量(UTF-8, 超长按字符边界截断) */
typedef struct {
    uint32_t time_ms;                 /* 这一行开始的时间; 没有时间戳的歌词里恒为 0 */
    char     text[NCM_LYRIC_TEXT_MAX];
} ncm_lyric_line_t;

typedef struct {
    bool     has_lyric;               /* lrc.lyric 非空 */
    bool     no_lyric;                /* 服务器明说没有(nolyric / uncollected) */
    char    *lrc;                     /* 歌词原文(malloc; has_lyric 为假时 NULL) */
    char    *trans;                   /* 外文翻译的原文(malloc; 没有就 NULL) —— 首版界面不用 */
} ncm_lyric_resp_t;

/* 返回同上。成功时 *count 是行数、*timed = 带时间戳。带时间戳时一行可能有多个时间标签, 拆成多行并按时间排好序;
 * 只有时间标签没有文字的行(表示上一句到此为止)丢掉; [offset:±毫秒] 会加上; [ti:] / [ar:] 这类元数据丢掉。
 * 不带时间戳时每个非空文字行算一行、time_ms 为 0。放不下的行丢弃 */
int ncm_resp_lyric(const char *json, ncm_lyric_resp_t *out);
void ncm_lyric_resp_free(ncm_lyric_resp_t *out);
int ncm_resp_lrc_parse(const char *lrc, ncm_lyric_line_t *lines, size_t max, size_t *count, bool *timed);

typedef struct {
    bool     ok;                 /* code 200 且地址非空 */
    int      code;               /* data[0].code(没有 = -1): 200 正常; 404 无版权; 其他见日志 */
    char     url[NCM_URL_MAX];   /* 剥离 query 之后的地址; ok 为假时是空串 */
    int      br;                 /* 实际码率(bps); 没有 = 0 */
    uint64_t size;               /* 文件大小(字节); 没有 = 0 */
    int32_t  expi_s;              /* 地址多少秒后过期(expi); 没有 = 0 */
    bool     trial;              /* freeTrialInfo 非空: 服务器只给试听片段 */
    char     level[12];          /* 音质等级("standard" / "exhigh" …); 没有 = 空串 */
    char     type[12];           /* 文件格式("mp3" / "flac" …); 没有 = 空串。播放器只解 mp3 */
} ncm_song_url_t;

/* 取播放地址(/api/song/enhance/player/url 或 /weapi/song/enhance/player/url)的响应。
 * 响应体 code 不是 200(例如登录态失效的 301)时返回 NCM_RESP_BAD_SHAPE, *out->code 是那个 code */
int ncm_resp_song_url(const char *json, ncm_song_url_t *out);

/* 把一份 JSON 的"形态"写成一行给人看: 对象列出字段名和类型, 数组给出长度和第一个元素的形态。
 * **不含任何值的内容**(字符串只给长度) —— 用来在板上探测没见过的响应、以后排查形态变化。
 * depth 是往下看几层; 写满 cap 就停。返回写入的字节数 */
size_t ncm_resp_shape(const char *json, int depth, char *out, size_t cap);

/* ==================== 请求侧的小规则(纯 C; 2026-11-29 架构重构从 app_ncm.c 收进来, 好做宿主测试) ==================== */

/* 表单编码(明文 api 用): 未保留字符原样, 其余 %XX。放不下就截断(以 0 结尾) */
void ncm_resp_url_encode(char *dst, size_t cap, const char *src);

/* 登录后服务器给的 __csrf 是一串十六进制: 是就拷进 out 并返回 true; 罐里没有、或不是十六进制 → false、out 置空 */
bool ncm_resp_csrf_token(const char *jar, char *out, size_t cap);

/* 响应顶层的 code; 不是 JSON、没有 code、不是数字 → def */
int ncm_resp_code(const char *json, int def);

/* 建连超过这个毫秒数算慢路 */
#define NCM_HOST_SLOW_MS 1000
/* 两个域名的建连毫秒数(-1 = 连不上) → 选哪个当首选: 首选(a)不慢就不动它;
 * a 连不上、或者 a 慢而另一个明显快(不到 a 的 1/4)就选 b */
int ncm_resp_host_choose(int a_ms, int b_ms);

/* 歌曲详情下一批取多少首: 第一批小(界面尽快有东西显示), 之后按这条路实测的下载速度放大。
 * 好路径(≥100KB/s)上 25 + 150 + 150 + …; 坏路径上每批只有 25 首 */
size_t ncm_resp_batch_size(size_t loaded, int kbps);

#ifdef __cplusplus
}
#endif
