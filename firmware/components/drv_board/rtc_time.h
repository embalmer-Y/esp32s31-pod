/*
 * rtc_time.h —— RTC 日历编解码纯函数(PCF85063 七寄存器 ↔ struct tm; 无 IDF 依赖)
 *
 * 寄存器顺序 = 芯片 0x04..0x0A: 秒 分 时 日 星期 月 年, 全部 BCD。
 * 位布局(NXP PCF85063 数据手册; 与 Linux 主线 rtc-pcf85063 一致):
 *   秒[7] = OS(振荡器停振标志, 写入有效时间即清); 时[7] = 12 小时模式(1) / 24 小时
 *   模式(0), 12 小时模式下时[5] = PM; 日[5:0]; 星期[2:0]; 月[7] = 世纪标志, 月[4:0]。
 * 纯函数, 宿主可测(tools/host_tests.sh test_rtc_time)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 本项目认作"有效墙钟"的年份闭区间: 下限 2024(与 app_assist_parse_localtime
 * 同口径), 上限 2099(PCF85063 年份只有两位) */
#define RTC_YEAR_MIN  2024
#define RTC_YEAR_MAX  2099

/* struct tm → 七寄存器。调用前须 rtc_cal_valid(tm) 为真: 写入即 24 小时模式,
 * OS 标志清零, 星期按日历推算(不采信 tm_wday) */
void rtc_regs_encode(const struct tm *tm, uint8_t regs[7]);

/* 七寄存器 → struct tm。返回 false = 任一字段不是合法 BCD 或数值越界
 * (tm 仍尽力填充, 调用方以返回值为准) */
bool rtc_regs_decode(const uint8_t regs[7], struct tm *tm);

/* 振荡器停振标志(VBAT 掉过/首次上电): 置位时日历内容不可信 */
static inline bool rtc_regs_osc_stopped(const uint8_t regs[7])
{
    return (regs[0] & 0x80u) != 0;
}

/* 日历合理性: 年在 [RTC_YEAR_MIN, RTC_YEAR_MAX], 月/日(含闰年)/时/分/秒在范围内 */
bool rtc_cal_valid(const struct tm *tm);

/* 星期 0=周日..6=周六(tm_wday 口径), 仅依赖公历(Sakamoto 算法); mon/day 从 1 起 */
int rtc_weekday(int year, int mon, int mday);

#ifdef __cplusplus
}
#endif
