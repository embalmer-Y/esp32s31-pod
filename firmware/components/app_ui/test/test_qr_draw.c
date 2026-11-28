/*
 * test_qr_draw.c —— 二维码"位图 → 画布像素"的回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_ui/ui -I firmware/components/cubecore/include \
 *       -I firmware/components/qrcodegen -o /tmp/test_qr_draw \
 *       firmware/components/app_ui/test/test_qr_draw.c \
 *       firmware/components/app_ui/ui/ui_qr_draw.c \
 *       firmware/components/cubecore/cube_qr.c firmware/components/qrcodegen/qrcodegen.c \
 *   && /tmp/test_qr_draw /tmp/esp-pod-qr
 *
 * 测的是整条链: 文本 →(cube_qr_encode)模块位图 →(ui_qr_draw)RGB565 画布, 也就是屏幕上
 * 二维码画布缓冲里的真实内容。结构检查证明每个模块是边长整数像素的纯色方块、码四周是白边、
 * 缓冲没有被写越界; 另外把画布存成灰度图并写一份清单(qr_draw_manifest.txt), 交给
 * tools/qr_decode_check.py 用真正的解码器读回原文 —— 那才证明"画出来的码扫得出来"。
 *
 * 用例的画布 / 模块大小与固件里两个页面的一致: 登录码 280×280、每模块 6px(ui_page_login.c);
 * 配网址 216×216、每模块 8px(ui_page_prov.c)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cube_qr.h"
#include "ui_qr_draw.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

#define LOGIN_URL "https://music.163.com/login?codekey="

static FILE *s_manifest;

/* 把一个用例画出来并逐像素检查, 再存图。返回 0 通过 */
static int check_case(const char *dir, const char *name, const char *text, int canvas, int px)
{
    uint8_t bits[512];
    uint8_t n8 = 0;
    if (!cube_qr_encode(text, bits, sizeof(bits), &n8)) {
        printf("  FAIL %s: 编码失败\n", name);
        s_fail++;
        return 1;
    }
    int n = n8;

    /* 堆上分配: 写越界会被地址检查器抓到 */
    uint16_t *buf = malloc((size_t)canvas * canvas * sizeof(uint16_t));
    if (buf == NULL) {
        printf("  FAIL %s: 内存不足\n", name);
        s_fail++;
        return 1;
    }
    for (size_t i = 0; i < (size_t)canvas * canvas; i++) buf[i] = 0x1234;   /* 先填脏值 */
    ui_qr_draw(buf, canvas, bits, n, px);

    int use_px = px;
    if (n * use_px > canvas) use_px = (canvas - 12) / n;
    int off = (canvas - n * use_px) / 2;
    int bad_border = 0, bad_module = 0;
    for (int y = 0; y < canvas; y++) {
        for (int x = 0; x < canvas; x++) {
            int dy = y - off;
            int dx = x - off;
            int my = (dy >= 0) ? dy / use_px : -1;
            int mx = (dx >= 0) ? dx / use_px : -1;
            int v = buf[(int64_t)y * canvas + x];
            if (mx >= 0 && my >= 0 && mx < n && my < n) {
                int want = cube_qr_module(bits, n, mx, my) ? 0x0000 : 0xFFFF;
                if (v != want) bad_module++;
            } else {
                if (v != 0xFFFF) bad_border++;
            }
        }
    }
    CHECK(bad_border == 0, "码外面(四边静区)必须全是白");
    CHECK(bad_module == 0, "每个模块内部必须是同一个颜色, 且与位图一致");
    CHECK(buf[(int64_t)off * canvas + off] == 0x0000, "码的左上角是查找图案, 必须是黑");
    CHECK(use_px >= 1 && off >= 6, "码放得下且四周至少 6 像素白边");
    /* 位图里每个黑的模块, 在画布上都能找到对应的黑方块(抽查四角与中心) */
    int probes[][2] = { {0, 0}, {n - 1, 0}, {0, n - 1}, {n / 2, n / 2}, {n - 1, n - 1} };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int cx = off + probes[i][0] * use_px + use_px / 2;
        int cy = off + probes[i][1] * use_px + use_px / 2;
        int v = buf[(int64_t)cy * canvas + cx];
        CHECK((v == 0x0000) == cube_qr_module(bits, n, probes[i][0], probes[i][1]),
              "模块中心像素的颜色与位图一致");
    }

    /* 存图(白 255 / 黑 0) + 清单, 交给解码器 */
    char path[512];
    snprintf(path, sizeof(path), "%s/qr_draw_%s.pgm", dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        printf("  FAIL 打不开 %s\n", path);
        s_fail++;
    } else {
        fprintf(f, "P5\n%d %d\n255\n", canvas, canvas);
        for (int64_t i = 0; i < (int64_t)canvas * canvas; i++) {
            unsigned char g = (buf[i] == 0x0000) ? 0 : 255;
            fwrite(&g, 1, 1, f);
        }
        fclose(f);
        fprintf(s_manifest, "%s\t%s\n", name, text);
    }
    printf("  %-10s 画布 %3d  模块 %2d×%2d  每模块 %dpx  白边 %dpx  文本 %zu 字节\n", name, canvas, n,
           n, use_px, off, strlen(text));
    free(buf);
    return 0;
}

/* M1 配网页最初的画法(码 + 四周各 1 个模块的白边正好填满 216 画布)。改写成共用函数后,
 * 同样的输入必须画出同样的像素 */
static void ref_draw_prov(uint16_t *buf, const uint8_t *bits, int n)
{
    const int canvas = 216;
    const int px = 8;
    for (int y = 0; y < canvas; y++) {
        int my = (y - 0) / px - 1;
        for (int x = 0; x < canvas; x++) {
            int mx = (x - 0) / px - 1;
            int black = 0;
            if (mx >= 0 && my >= 0 && mx < n && my < n) {
                int i = my * n + mx;
                black = ((bits[i >> 3] >> (7 - (i & 7))) & 1) != 0;
            }
            buf[y * canvas + x] = black ? 0x0000 : 0xFFFF;
        }
    }
}

static void test_degenerate(void)
{
    uint16_t buf[16 * 16];
    for (size_t i = 0; i < 256; i++) buf[i] = 0x1234;
    ui_qr_draw(buf, 16, NULL, 25, 8);                 /* 没有位图: 铺白 */
    for (size_t i = 0; i < 256; i++) CHECK(buf[i] == 0xFFFF, "位图为空: 整张白");
    for (size_t i = 0; i < 256; i++) buf[i] = 0x1234;
    ui_qr_draw(buf, 16, (const uint8_t *)"\xFF", 0, 8);   /* n = 0: 铺白 */
    for (size_t i = 0; i < 256; i++) CHECK(buf[i] == 0xFFFF, "n = 0: 整张白");
    ui_qr_draw(NULL, 16, (const uint8_t *)"\xFF", 25, 8); /* 空指针: 不崩 */
    ui_qr_draw(buf, 0, (const uint8_t *)"\xFF", 25, 8);   /* 画布 0: 不崩, 不写 */
    CHECK(buf[0] == 0xFFFF, "画布为 0 时不写缓冲");
    ui_qr_draw(buf, 16, (const uint8_t *)"\xFF\x00\x00\x00\x00\x00\x00\x00", 21, 8);
    /* 21 模块放不进 16 画布: (16-12)/21 = 0 → 放弃, 整张白 */
    for (size_t i = 0; i < 256; i++) CHECK(buf[i] == 0xFFFF, "怎么都放不下: 整张白");
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : "/tmp/esp-pod-qr";
    char path[512];
    snprintf(path, sizeof(path), "%s/qr_draw_manifest.txt", dir);
    s_manifest = fopen(path, "w");
    if (s_manifest == NULL) {
        printf("打不开 %s\n", path);
        return 2;
    }
    printf("test_qr_draw:\n");
    printf("  各用例\n");
    char text[320];
    /* 登录码: key 实测 36 字符(版本 5); 另取短一点和长一点的, 覆盖相邻版本 */
    snprintf(text, sizeof(text), LOGIN_URL "a1b2c3d4e5f6g7h8i9");                 /* 18 → 版本 4 */
    check_case(dir, "login18", text, 280, 6);
    snprintf(text, sizeof(text), LOGIN_URL "a1b2c3d4-5e6f-7890-abcd-ef1234567890"); /* 36 → 版本 5 */
    check_case(dir, "login36", text, 280, 6);
    snprintf(text, sizeof(text), LOGIN_URL "a1b2c3d4-5e6f-7890-abcd-ef1234567890-abcdefghij12345");
    check_case(dir, "login55", text, 280, 6);                                         /* 55 → 版本 6 */
    /* 配网址 */
    snprintf(text, sizeof(text), "http://192.168.4.1");
    check_case(dir, "prov", text, 216, 8);
    /* 长文本: 200 位纯数字走数字模式, 只用到版本 5(37 模块), 6px 放得下。
     * "码比画布大就自动缩小"这条路径我们的内容走不到(登录地址最长约 70 字节 = 版本 5),
     * 由下面"怎么都放不下"的用例兜底 */
    for (size_t i = 0; i < 200; i++) text[i] = (char)('0' + i % 10);
    text[200] = 0;
    check_case(dir, "digits200", text, 280, 6);

    printf("  与 M1 最初的画法一致\n");
    {
        uint8_t bits[512];
        uint8_t n8 = 0;
        CHECK(cube_qr_encode("http://192.168.4.1", bits, sizeof(bits), &n8), "编码");
        uint16_t *a = malloc(216 * 216 * sizeof(uint16_t));
        uint16_t *b = malloc(216 * 216 * sizeof(uint16_t));
        CHECK(a != NULL && b != NULL, "内存");
        if (a != NULL && b != NULL) {
            memset(a, 0x55, 216 * 216 * sizeof(uint16_t));
            memset(b, 0x55, 216 * 216 * sizeof(uint16_t));
            ref_draw_prov(a, bits, n8);
            ui_qr_draw(b, 216, bits, n8, 8);
            CHECK(memcmp(a, b, 216 * 216 * sizeof(uint16_t)) == 0,
                  "配网页的码: 共用函数与最初的画法逐像素相同");
        }
        free(a);
        free(b);
    }

    printf("  没有码 / 放不下\n");
    test_degenerate();

    fclose(s_manifest);
    if (s_fail == 0) printf("PASS\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
