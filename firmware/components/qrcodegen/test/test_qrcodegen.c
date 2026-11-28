/*
 * test_qrcodegen.c —— 二维码编码库的宿主验收(自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -Wall -Wextra -I firmware/components/qrcodegen \
 *       -o /tmp/test_qrcodegen firmware/components/qrcodegen/test/test_qrcodegen.c \
 *       firmware/components/qrcodegen/qrcodegen.c
 *   /tmp/test_qrcodegen [输出目录]
 *
 * 做两件事:
 *   1. 结构检查(不依赖外部工具): 尺寸合法、三个角的查找图案是黑的、查找图案外面一圈是白的、
 *      同一输入两次生成逐位相同、超长输入被拒绝;
 *   2. 把每个测试文本生成的二维码写成 PGM(P5, 每像素 1 字节)图像(每模块 8 像素, 四周 4 个
 *      模块的白边),
 *      外部脚本再用解码器把它们读回来与原文比对(tools/qr_decode_check.py, 需要 OpenCV) ——
 *      这一步才真正证明"生成的码能被扫出来"。测试文本覆盖本项目要用的两种: 配网页地址、
 *      登录页地址(带不同长度的 key)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qrcodegen.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

#define QR_MAX_VERSION 10        /* 本项目够用了: 版本 10 的字节容量远超任何登录地址 */

typedef struct {
    const char *name;
    const char *text;
} sample_t;

/* 测试文本(与 tools/qr_decode_check.py 里的清单一致, 靠 name 对应) */
static const sample_t SAMPLES[] = {
    { "prov_url",   "http://192.168.4.1" },
    { "login_a",    "https://music.163.com/login?codekey=abc123XY" },
    { "login_b",    "https://music.163.com/login?codekey=0123456789abcdef0123456789abcdef" },
    { "hello",      "HELLO WORLD" },
    { "digits",     "1234567890" },
    { "utf8",       "\xE7\xBD\x91\xE6\x98\x93\xE4\xBA\x91" },   /* "网易云音乐" */
    { "empty",      "" },
};

/* 查找图案(7×7)的外框和中心必须是黑的, 外面一圈分隔必须是白的 */
static void check_finder(const uint8_t *q, int n, int ox, int oy, const char *corner)
{
    for (int i = -1; i <= 7; i++) {
        for (int j = -1; j <= 7; j++) {
            int x = ox + i, y = oy + j;
            int edge = (i == 0 || i == 6 || j == 0 || j == 6);
            int inside = (i >= 0 && i <= 6 && j >= 0 && j <= 6);
            int center = (i >= 2 && i <= 4 && j >= 2 && j <= 4);
            int want = inside && (edge || center);           /* 其余是白的环形 */
            char msg[96];
            snprintf(msg, sizeof(msg), "%s 查找图案 (%d,%d) 模块颜色", corner, i, j);
            CHECK(qrcodegen_getModule(q, x, y) == want, msg);
        }
    }
}

/* PGM(P5): 头之后每像素 1 字节, 0 = 黑, 255 = 白, 自顶向下逐行 */
static int write_pgm(const char *dir, const char *name, const uint8_t *q)
{
    int n = qrcodegen_getSize(q);
    const int quiet = 4, px = 8;
    int modules = n + 2 * quiet;
    int w = modules * px;
    char path[512];
    snprintf(path, sizeof(path), "%s/qr_%s.pgm", dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL) return -1;
    fprintf(f, "P5\n%d %d\n255\n", w, w);
    unsigned char *row = malloc((size_t)w);
    for (int my = 0; my < modules; my++) {
        for (int mx = 0; mx < modules; mx++) {
            int in = (mx >= quiet && my >= quiet && mx < quiet + n && my < quiet + n);
            unsigned char v = (in && qrcodegen_getModule(q, mx - quiet, my - quiet)) ? 0x00 : 0xFF;
            memset(row + mx * px, v, (size_t)px);
        }
        for (int r = 0; r < px; r++) fwrite(row, 1, (size_t)w, f);
    }
    free(row);
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : NULL;
    static uint8_t q1[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
    static uint8_t q2[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
    static uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
    const size_t n_samples = sizeof(SAMPLES) / sizeof(SAMPLES[0]);

    for (size_t i = 0; i < n_samples; i++) {
        const sample_t *s = &SAMPLES[i];
        bool ok = qrcodegen_encodeText(s->text, tmp, q1, qrcodegen_Ecc_MEDIUM, 1, QR_MAX_VERSION,
                                      qrcodegen_Mask_AUTO, true);
        CHECK(ok, s->name);
        if (!ok) continue;

        int n = qrcodegen_getSize(q1);
        CHECK(n >= 21 && n <= 21 + 4 * (QR_MAX_VERSION - 1) && (n - 21) % 4 == 0, "尺寸是 21+4k");
        check_finder(q1, n, 0, 0, "左上");
        check_finder(q1, n, n - 7, 0, "右上");
        check_finder(q1, n, 0, n - 7, "左下");

        /* 同一输入再生成一次: 逐位相同(自动掩码的选择必须是确定的) */
        bool ok2 = qrcodegen_encodeText(s->text, tmp, q2, qrcodegen_Ecc_MEDIUM, 1, QR_MAX_VERSION,
                                       qrcodegen_Mask_AUTO, true);
        CHECK(ok2 && qrcodegen_getSize(q2) == n && memcmp(q1, q2, sizeof(q1)) == 0, "两次生成结果相同");

        printf("  %-9s 版本 %-2d (%2d×%-2d 模块) 文本 %zu 字节\n", s->name, (n - 21) / 4 + 1, n, n,
               strlen(s->text));
        if (dir != NULL) {
            CHECK(write_pgm(dir, s->name, q1) == 0, "写出 PGM 图像");
        }
    }

    /* 超过版本 10 容量的输入: 被拒绝(返回 false), 不崩溃 */
    {
        static char longtext[2000];
        memset(longtext, 'a', sizeof(longtext) - 1);
        longtext[sizeof(longtext) - 1] = 0;
        for (size_t len = 300; len <= 1900; len += 200) {
            longtext[len] = 0;
            bool ok = qrcodegen_encodeText(longtext, tmp, q1, qrcodegen_Ecc_LOW, 1, QR_MAX_VERSION,
                                           qrcodegen_Mask_AUTO, false);
            CHECK(ok == false, "超长输入被拒绝");
            longtext[len] = 'a';
        }
    }

    if (dir != NULL) {
        /* 清单: 解码脚本按它逐个核对 */
        char path[512];
        snprintf(path, sizeof(path), "%s/qr_manifest.txt", dir);
        FILE *f = fopen(path, "w");
        CHECK(f != NULL, "写出清单");
        if (f != NULL) {
            for (size_t i = 0; i < n_samples; i++) fprintf(f, "%s\t%s\n", SAMPLES[i].name, SAMPLES[i].text);
            fclose(f);
        }
        /* 额外: 一批不同长度的登录地址, 专门给解码脚本看"多长都能扫"(不参与结构断言) */
        for (int len = 1; len <= 64; len++) {
            char text[128];
            char key[80];
            for (int k = 0; k < len; k++) key[k] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"[k % 62];
            key[len] = 0;
            snprintf(text, sizeof(text), "https://music.163.com/login?codekey=%s", key);
            if (!qrcodegen_encodeText(text, tmp, q1, qrcodegen_Ecc_MEDIUM, 1, QR_MAX_VERSION,
                                      qrcodegen_Mask_AUTO, true)) {
                CHECK(false, "登录地址生成失败");
                continue;
            }
            char name[32];
            snprintf(name, sizeof(name), "loginlen%02d", len);
            write_pgm(dir, name, q1);
        }
    }

    if (s_fail == 0) {
        printf("test_qrcodegen: PASS\n");
        return 0;
    }
    printf("test_qrcodegen: %d FAIL\n", s_fail);
    return 1;
}
