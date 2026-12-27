/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PISSARRO_RTC_H
#define _PISSARRO_RTC_H

#include <linux/errno.h>
#include <linux/rtc.h>

/* Rely's rtc-mt6358.c: both TC_SEC and AL_SEC start a bank of seven
 * 16-bit registers. LK, Android and the PMIC agree on 0 = 1968 (leap).
 * rtc_time counts years from 1900 and Linux only accepts dates from 1970.
 */
#define PISSARRO_RTC_YEAR_BASE 68

static inline void pissarro_rtc_decode(struct rtc_time *tm, const unsigned short *reg)
{
	tm->tm_sec = reg[0] & 0x3f;
	tm->tm_min = reg[1] & 0x3f;
	tm->tm_hour = reg[2] & 0x1f;
	tm->tm_mday = reg[3] & 0x1f;
	tm->tm_mon = (reg[5] & 0xf) - 1;
	tm->tm_year = (reg[6] & 0x7f) + PISSARRO_RTC_YEAR_BASE;
}

/* The RTC class validates the calendar. Do not truncate a year, overwrite
 * fuel-gauge spare bytes, or change the ignored day-of-week alarm register.
 */
static inline int pissarro_rtc_encode(unsigned short *reg, const struct rtc_time *tm)
{
	if (tm->tm_year < 70 || tm->tm_year > PISSARRO_RTC_YEAR_BASE + 0x7f)
		return -ERANGE;
	reg[0] = (reg[0] & ~0x3f) | tm->tm_sec;
	reg[1] = (reg[1] & ~0x3f) | tm->tm_min;
	reg[2] = (reg[2] & ~0x1f) | tm->tm_hour;
	reg[3] = (reg[3] & ~0x1f) | tm->tm_mday;
	reg[5] = (reg[5] & ~0xf) | (tm->tm_mon + 1);
	reg[6] = (reg[6] & ~0x7f) | (tm->tm_year - PISSARRO_RTC_YEAR_BASE);
	return 0;
}

#endif
