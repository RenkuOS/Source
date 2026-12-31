/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_MATH64_H
#define _LINUX_MATH64_H

#include <linux/types.h>

static inline u64 div_u64_rem(u64 dividend, u32 divisor, u32 *remainder)
{
	*remainder = (u32)(dividend % divisor);
	return dividend / divisor;
}

static inline u64 div_u64(u64 dividend, u32 divisor)
{
	return dividend / divisor;
}

static inline s64 div_s64_rem(s64 dividend, s32 divisor, s32 *remainder)
{
	*remainder = (s32)(dividend % divisor);
	return dividend / divisor;
}

static inline s64 div_s64(s64 dividend, s32 divisor)
{
	return dividend / divisor;
}

static inline u64 div64_u64(u64 dividend, u64 divisor)
{
	return dividend / divisor;
}

static inline s64 div64_s64(s64 dividend, s64 divisor)
{
	return dividend / divisor;
}

static inline u64 div64_ul(u64 dividend, unsigned long divisor)
{
	return dividend / divisor;
}

#define DIV_ROUND_CLOSEST_ULL(x, divisor) ({ \
	unsigned long long __x = (x); \
	unsigned long long __d = (divisor); \
	(__x + (__d / 2)) / __d; \
})

#define do_div(n, base) ({ \
	u32 __base = (base); \
	u32 __rem = (u32)((u64)(n) % __base); \
	(n) = (u64)(n) / __base; \
	__rem; \
})

static inline u32 int_sqrt64(u64 x)
{
	u64 b, m, y = 0;
	if (x <= 1)
		return (u32)x;
	m = 1ULL << ((63 - __builtin_clzll(x)) & ~1);
	while (m != 0) {
		b = y + m;
		y >>= 1;
		if (x >= b) {
			x -= b;
			y += m;
		}
		m >>= 2;
	}
	return (u32)y;
}

static inline unsigned long int_sqrt(unsigned long x)
{
	return (unsigned long)int_sqrt64((u64)x);
}

#endif /* _LINUX_MATH64_H */
