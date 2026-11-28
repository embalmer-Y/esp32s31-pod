/*
 * test_rtc_time.c —— RTC 日历编解码回归(宿主, 自带 main; S31 Pod 板级基础批)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/drv_board -o /tmp/test_rtc_time \
 *       firmware/components/drv_board/test/test_rtc_time.c \
 *       firmware/components/drv_board/rtc_time.c \
 *   && /tmp/test_rtc_time
 *
 * 覆盖: 七寄存器 BCD 编解码往返 / 期望字节逐位核对 / 星期推算 / 停振标志 /
 * 非法 BCD 与越界 / 12 小时模式旧值解码 / 日历合理性(闰年、年份区间)。
 * 期望值按 NXP PCF85063 寄存器位布局手工推出(见 rtc_time.h)。
 */
#include <stdio.h>
#include <string.h>

#include "rtc_time.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static struct tm mk(int year, int mon, int mday, int hour, int min, int sec)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = mon - 1;
    t.tm_mday = mday;
    t.tm_hour = hour;
    t.tm_min = min;
    t.tm_sec = sec;
    return t;
}

static void test_roundtrip(void)
{
    static const struct { int y, mo, d, h, mi, s, wd; } cases[] = {
        { 2024,  1,  1,  0,  0,  0, 1 },    /* 周一 */
        { 2024,  2, 29, 12, 34, 56, 4 },    /* 闰日, 周四 */
        { 2026, 11, 27, 18,  9, 20, 5 },    /* 周五 */
        { 2026, 11, 27, 23, 59, 59, 5 },
        { 2099, 12, 31, 23, 59, 59, 4 },    /* 周四 */
        { 2024,  3,  1,  8,  7,  6, 5 },    /* 周五 */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct tm in = mk(cases[i].y, cases[i].mo, cases[i].d, cases[i].h, cases[i].mi, cases[i].s);
        uint8_t regs[7] = { 0 };
        rtc_regs_encode(&in, regs);
        CHECK(regs[0] >> 7 == 0 && regs[2] >> 7 == 0, "encode: OS 与 12h 位必须为 0");
        CHECK(regs[4] == cases[i].wd, "encode: 星期按日历推算");
        struct tm out;
        memset(&out, 0xA5, sizeof(out));
        bool ok = rtc_regs_decode(regs, &out);
        CHECK(ok, "decode 合法寄存器应成功");
        CHECK(out.tm_year == in.tm_year && out.tm_mon == in.tm_mon && out.tm_mday == in.tm_mday &&
              out.tm_hour == in.tm_hour && out.tm_min == in.tm_min && out.tm_sec == in.tm_sec,
              "roundtrip 六个日历字段一致");
        CHECK(out.tm_wday == cases[i].wd, "roundtrip 星期一致");
        CHECK(rtc_cal_valid(&out), "roundtrip 结果应是有效日历");
        CHECK(!rtc_regs_osc_stopped(regs), "编码后停振标志为 0");
    }
}

static void test_expected_bytes(void)
{
    /* 2026-11-27 18:09:20 → 秒 分 时 日 星期 月 年(BCD) */
    struct tm t = mk(2026, 11, 27, 18, 9, 20);
    uint8_t r[7];
    rtc_regs_encode(&t, r);
    const uint8_t want[7] = { 0x20, 0x09, 0x18, 0x27, 0x05, 0x11, 0x26 };
    CHECK(memcmp(r, want, sizeof(want)) == 0, "2026-11-27 18:09:20 期望字节");
}

static void test_weekday(void)
{
    /* 已知日期: 1970-01-01 周四, 2000-01-01 周六, 2025-07-04 周五, 2026-02-28 周六 */
    CHECK(rtc_weekday(1970, 1, 1) == 4, "1970-01-01 周四");
    CHECK(rtc_weekday(2000, 1, 1) == 6, "2000-01-01 周六");
    CHECK(rtc_weekday(2000, 2, 29) == 2, "2000-02-29 周二(闰年 2 月)");
    CHECK(rtc_weekday(2025, 7, 4) == 5, "2025-07-04 周五");
    CHECK(rtc_weekday(2026, 2, 28) == 6, "2026-02-28 周六");
    CHECK(rtc_weekday(2026, 3, 1) == 0, "2026-03-01 周日");
}

static void test_invalid(void)
{
    struct tm t;
    /* 上电默认全 0: 日/月为 0 → 解码判非法; 年份 2000 也不在有效区间 */
    uint8_t zero[7] = { 0 };
    CHECK(!rtc_regs_decode(zero, &t), "全 0: 日/月为 0, 解码应判非法");
    CHECK(t.tm_year == 100 && t.tm_mon == -1 && t.tm_mday == 0,
          "全 0 尽力填充(月字段按 0−1 = −1, 调用方以返回值为准)");
    CHECK(!rtc_cal_valid(&t), "全 0 不是有效日历");

    /* 停振标志 */
    uint8_t os[7] = { 0x80, 0x00, 0x12, 0x27, 0x05, 0x11, 0x26 };
    CHECK(rtc_regs_osc_stopped(os), "秒寄存器 bit7 = 停振标志");
    CHECK(!rtc_regs_osc_stopped(zero), "bit7 清零 = 未停振");

    /* 非法 BCD: 六个 BCD 字段(秒 分 时 日 月 年)任一个位 >9 都判非法;
     * 星期寄存器(下标 4)是纯二进制 0~6, 不走 BCD 校验 */
    static const int bcd_idx[6] = { 0, 1, 2, 3, 5, 6 };
    for (size_t i = 0; i < sizeof(bcd_idx) / sizeof(bcd_idx[0]); i++) {
        uint8_t r[7] = { 0x20, 0x09, 0x18, 0x27, 0x05, 0x11, 0x26 };
        r[bcd_idx[i]] |= 0x0A;                           /* 个位 = A */
        CHECK(!rtc_regs_decode(r, &t), "BCD 个位 >9 应判非法");
    }
    const uint8_t over[7] = { 0x60, 0x59, 0x23, 0x31, 0x05, 0x12, 0x26 };  /* 60 秒 */
    CHECK(!rtc_regs_decode(over, &t), "秒十位 6 应判非法");
    const uint8_t hour24[7] = { 0x00, 0x00, 0x24, 0x01, 0x01, 0x01, 0x26 }; /* 24 时 */
    CHECK(!rtc_regs_decode(hour24, &t), "小时 24 应判非法");
    const uint8_t mon13[7] = { 0x00, 0x00, 0x12, 0x01, 0x01, 0x13, 0x26 };  /* 13 月 */
    CHECK(!rtc_regs_decode(mon13, &t), "月份 13 应判非法");
    const uint8_t day0[7] = { 0x00, 0x00, 0x12, 0x00, 0x01, 0x01, 0x26 };   /* 0 日 */
    CHECK(!rtc_regs_decode(day0, &t), "日 0 应判非法");
}

static void test_12h_mode(void)
{
    struct tm t;
    uint8_t r[7] = { 0x00, 0x30, 0x00, 0x15, 0x02, 0x06, 0x26 };
    r[2] = 0x80 | 0x01;                   /* 12h 模式, 1 AM */
    CHECK(rtc_regs_decode(r, &t) && t.tm_hour == 1, "12h: 1 AM → 1");
    r[2] = 0x80 | 0x20 | 0x01;            /* 1 PM */
    CHECK(rtc_regs_decode(r, &t) && t.tm_hour == 13, "12h: 1 PM → 13");
    r[2] = 0x80 | 0x12;                   /* 12 AM */
    CHECK(rtc_regs_decode(r, &t) && t.tm_hour == 0, "12h: 12 AM → 0");
    r[2] = 0x80 | 0x20 | 0x12;            /* 12 PM */
    CHECK(rtc_regs_decode(r, &t) && t.tm_hour == 12, "12h: 12 PM → 12");
    r[2] = 0x80 | 0x13;                   /* 12h 模式下 13 非法 */
    CHECK(!rtc_regs_decode(r, &t), "12h: 13 应判非法");
}

static void test_cal_valid(void)
{
    CHECK(rtc_cal_valid(NULL) == false, "NULL 拒绝");
    struct tm t = mk(2024, 2, 29, 0, 0, 0);
    CHECK(rtc_cal_valid(&t), "2024-02-29 有效(闰年)");
    t = mk(2025, 2, 29, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "2025-02-29 无效");
    t = mk(2000, 2, 29, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "2000-02-29 在区间外(年 < 2024)");
    t = mk(2023, 12, 31, 23, 59, 59);
    CHECK(!rtc_cal_valid(&t), "2023 在区间外");
    t = mk(2024, 1, 1, 0, 0, 0);
    CHECK(rtc_cal_valid(&t), "2024-01-01 是区间下限");
    t = mk(2099, 12, 31, 23, 59, 59);
    CHECK(rtc_cal_valid(&t), "2099-12-31 23:59:59 是区间上限");
    t = mk(2100, 1, 1, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "2100 在区间外");
    t = mk(2026, 4, 31, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "4 月 31 日无效");
    t = mk(2026, 11, 27, 24, 0, 0);
    CHECK(!rtc_cal_valid(&t), "小时 24 无效");
    t = mk(2026, 11, 27, 12, 60, 0);
    CHECK(!rtc_cal_valid(&t), "分 60 无效");
    t = mk(2026, 11, 0, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "日 0 无效");
    t = mk(2026, 0, 1, 0, 0, 0);
    CHECK(!rtc_cal_valid(&t), "月 0 无效");
}

int main(void)
{
    test_roundtrip();
    test_expected_bytes();
    test_weekday();
    test_invalid();
    test_12h_mode();
    test_cal_valid();
    if (s_fail == 0) {
        printf("test_rtc_time: PASS\n");
        return 0;
    }
    printf("test_rtc_time: %d FAIL\n", s_fail);
    return 1;
}
