/*
 * rtc_time.c —— RTC 日历编解码纯函数实现(说明见 rtc_time.h)
 */
#include "rtc_time.h"

static uint8_t bcd(uint8_t v)
{
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

/* 取掩码内的两位 BCD: 高位十位不得超 hi_max, 个位不得超 9 */
static bool bcd_get(uint8_t v, uint8_t mask, uint8_t hi_max, uint8_t *out)
{
    uint8_t x = v & mask;
    uint8_t hi = x >> 4;
    uint8_t lo = x & 0x0F;
    if (lo > 9 || hi > hi_max) return false;
    *out = (uint8_t)(hi * 10 + lo);
    return true;
}

int rtc_weekday(int year, int mon, int mday)
{
    static const uint8_t offs[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (mon < 1 || mon > 12 || mday < 1) return 0;
    if (mon < 3) year -= 1;                 /* 1/2 月算作上一年 */
    return (year + year / 4 - year / 100 + year / 400 + offs[mon - 1] + mday) % 7;
}

bool rtc_cal_valid(const struct tm *tm)
{
    static const uint8_t mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (tm == NULL) return false;
    int year = tm->tm_year + 1900;
    int mon = tm->tm_mon + 1;
    if (year < RTC_YEAR_MIN || year > RTC_YEAR_MAX) return false;
    if (mon < 1 || mon > 12) return false;
    int dmax = mdays[mon - 1];
    bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    if (mon == 2 && leap) dmax = 29;
    return tm->tm_mday >= 1 && tm->tm_mday <= dmax &&
           tm->tm_hour >= 0 && tm->tm_hour <= 23 &&
           tm->tm_min >= 0 && tm->tm_min <= 59 &&
           tm->tm_sec >= 0 && tm->tm_sec <= 59;
}

void rtc_regs_encode(const struct tm *tm, uint8_t regs[7])
{
    regs[0] = bcd((uint8_t)tm->tm_sec);         /* [7] OS = 0 */
    regs[1] = bcd((uint8_t)tm->tm_min);
    regs[2] = bcd((uint8_t)tm->tm_hour);        /* [7] = 0: 24 小时模式 */
    regs[3] = bcd((uint8_t)tm->tm_mday);
    regs[4] = (uint8_t)rtc_weekday(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday);
    regs[5] = bcd((uint8_t)(tm->tm_mon + 1));   /* [7] 世纪标志 = 0(20xx) */
    regs[6] = bcd((uint8_t)(tm->tm_year - 100));/* 2000~2099 → 00~99 */
}

bool rtc_regs_decode(const uint8_t regs[7], struct tm *tm)
{
    uint8_t sec = 0, min = 0, hour = 0, day = 0, mon = 0, yy = 0;
    bool ok = true;

    ok &= bcd_get(regs[0], 0x7F, 5, &sec);
    if (sec > 59) ok = false;
    ok &= bcd_get(regs[1], 0x7F, 5, &min);
    if (min > 59) ok = false;

    if (regs[2] & 0x80u) {
        /* 12 小时模式: [4:0] 为 1~12, [5] 为 PM。本驱动只写 24 小时格式,
         * 此分支只在上电默认/他人写入的旧值时走到 */
        ok &= bcd_get(regs[2], 0x1F, 1, &hour);
        if (hour < 1 || hour > 12) ok = false;
        hour = (uint8_t)((hour % 12) + ((regs[2] & 0x20u) ? 12 : 0));
    } else {
        ok &= bcd_get(regs[2], 0x3F, 2, &hour);
        if (hour > 23) ok = false;
    }

    ok &= bcd_get(regs[3], 0x3F, 3, &day);
    if (day < 1 || day > 31) ok = false;
    ok &= bcd_get(regs[5], 0x1F, 1, &mon);
    if (mon < 1 || mon > 12) ok = false;
    ok &= bcd_get(regs[6], 0xFF, 9, &yy);

    if (tm != NULL) {
        tm->tm_sec = sec;
        tm->tm_min = min;
        tm->tm_hour = hour;
        tm->tm_mday = day;
        tm->tm_mon = mon - 1;
        tm->tm_year = 100 + yy;                /* 固定 20xx */
        tm->tm_wday = regs[4] & 0x07;
        tm->tm_yday = 0;
        tm->tm_isdst = -1;
    }
    return ok;
}
