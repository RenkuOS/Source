/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_DELAY_H
#define _LINUX_DELAY_H

#include <linux/types.h>

void b43ac_udelay(unsigned long usecs);
void b43ac_msleep(unsigned int msecs);
void b43ac_usleep_range(unsigned long min_us, unsigned long max_us);

#define udelay(us)               b43ac_udelay(us)
#define mdelay(ms)               b43ac_udelay((unsigned long)(ms) * 1000UL)
#define ndelay(ns)               b43ac_udelay(((ns) + 999UL) / 1000UL)
#define msleep(ms)               b43ac_msleep(ms)
#define msleep_interruptible(ms) (b43ac_msleep(ms), 0U)
#define ssleep(s)                b43ac_msleep((s) * 1000U)
#define usleep_range(min, max)   b43ac_usleep_range((min), (max))
#define fsleep(us) do { \
	unsigned long __us = (us); \
	if (__us <= 10) udelay(__us); \
	else if (__us <= 20000) usleep_range(__us, __us * 2); \
	else msleep((__us + 999) / 1000); \
} while (0)

#endif /* _LINUX_DELAY_H */
