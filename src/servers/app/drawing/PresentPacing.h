/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef PRESENT_PACING_H
#define PRESENT_PACING_H


#ifndef __cplusplus
#	include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>


/* Reasonable display refresh interval bounds: 1000 Hz (1 ms) .. 1 Hz (1 s). */
#define RENKU_PRESENT_INTERVAL_MIN_US	1000LL
#define RENKU_PRESENT_INTERVAL_MAX_US	1000000LL


/*!	Validates a caller-provided struct size against the minimum required
	version size.
*/
static inline bool
present_feedback_size_valid(uint32_t structSize, size_t minSize)
{
	return (size_t)structSize >= minSize;
}


/*!	Sanitizes a driver-reported refresh interval, falling back to
	\a fallbackInterval when zero or outside sane display bounds.
*/
static inline int64_t
present_sanitize_interval(int64_t reportedInterval, int64_t fallbackInterval)
{
	if (reportedInterval < RENKU_PRESENT_INTERVAL_MIN_US
		|| reportedInterval > RENKU_PRESENT_INTERVAL_MAX_US) {
		return fallbackInterval;
	}
	return reportedInterval;
}


/*!	Computes the next frame deadline given current time \a now, the last
	completed flip timestamp \a flipTime, and the sanitized refresh interval
	\a interval.

	When \a flipTime is valid (> 0 and not in the future relative to \a now),
	returns the earliest phase-locked tick `flipTime + k * interval` that is
	strictly after \a now (with k >= 1). Otherwise returns `now + interval`.
*/
static inline int64_t
present_next_deadline(int64_t now, int64_t flipTime, int64_t interval)
{
	if (interval <= 0)
		return now;

	if (flipTime <= 0 || flipTime > now)
		return now + interval;

	int64_t elapsed = now - flipTime;
	int64_t steps = (elapsed / interval) + 1;
	return flipTime + steps * interval;
}


#endif	// PRESENT_PACING_H
