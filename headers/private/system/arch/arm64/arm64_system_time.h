/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYSTEM_ARCH_ARM64_SYSTEM_TIME_H
#define _SYSTEM_ARCH_ARM64_SYSTEM_TIME_H


#include <SupportDefs.h>


/*!	Converts generic timer ticks to microseconds without a division:

		us = ticks * integer + ((ticks * fraction) >> (64 + shift))

	where 1000000 / CNTFRQ = integer + fraction / 2^(64 + shift). fraction is
	rounded up and shift chosen so that fraction uses all 64 bits, which makes
	the result exactly floor(ticks * 1000000 / CNTFRQ) as long as
	ticks <= 2^(64 + shift) * gcd(1000000, CNTFRQ) / CNTFRQ: 299 years of
	uptime at 1 GHz, thousands of years at the usual 19.2 to 62.5 MHz.

	The kernel computes the factors once at boot and publishes them in the
	commpage (arch_real_time_data), from where libroot copies them.
*/
struct arm64_system_time_conversion {
	uint64	fraction;
	uint64	integer;
	uint32	shift;
	uint32	counter_erratum;
		// non-zero: Allwinner A64 erratum UNKNOWN1, read the counter with
		// arm64_read_counter_filtered()
};


#ifdef __cplusplus
extern "C" {
#endif

/*!	The factors system_time() uses, in the kernel and in libroot, zero until
	set: the kernel sets them in arch_platform_init(), libroot in
	__arch_init_time(). Until then system_time() returns 0.
*/
extern struct arm64_system_time_conversion __arm64_system_time_conversion
	__attribute__((visibility("hidden")));

#ifdef __cplusplus
}
#endif


static inline bigtime_t
arm64_ticks_to_system_time(uint64 ticks,
	const struct arm64_system_time_conversion* conversion)
{
	return ticks * conversion->integer
		+ ((uint64)(((unsigned __int128)ticks * conversion->fraction) >> 64)
			>> conversion->shift);
}


/*!	Computes the factors for a counter of \a frequency Hz (CNTFRQ_EL0, which
	is 32 bits wide, non-zero). counter_erratum is left at 0.
	The kernel has no 128-bit division helper, so the fraction comes from a
	bitwise long division; this runs once at boot.
*/
static inline void
arm64_init_system_time_conversion(uint64 frequency,
	struct arm64_system_time_conversion* conversion)
{
	uint64 remainder = 1000000 % frequency;
	uint64 fraction = 0;
	uint32 shift = 0;
	uint32 i;

	// For frequency > 1 MHz, integer is 0: scale the fraction up so that
	// its top bit is set.
	while (((uint64)1000000 << (shift + 1)) < frequency)
		shift++;

	// fraction = ceil(remainder * 2^(64 + shift) / frequency), which is
	// below 2^64 by the choice of shift. remainder < frequency < 2^32, so
	// shifting it left cannot overflow.
	for (i = 0; i < 64 + shift; i++) {
		remainder <<= 1;
		fraction <<= 1;
		if (remainder >= frequency) {
			remainder -= frequency;
			fraction |= 1;
		}
	}
	if (remainder != 0)
		fraction++;

	conversion->fraction = fraction;
	conversion->integer = 1000000 / frequency;
	conversion->shift = shift;
	conversion->counter_erratum = 0;
}


#endif	/* _SYSTEM_ARCH_ARM64_SYSTEM_TIME_H */
