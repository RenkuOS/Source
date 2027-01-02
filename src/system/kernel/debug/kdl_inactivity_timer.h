/*
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_DEBUG_KDL_INACTIVITY_TIMER_H
#define _KERNEL_DEBUG_KDL_INACTIVITY_TIMER_H


#include <string.h>

#if defined(_KERNEL_MODE) || defined(__HAIKU__)
#	include <SupportDefs.h>
#else
#	include <stddef.h>
#	include <stdint.h>
typedef int64_t bigtime_t;
typedef int64_t int64;
typedef uint64_t uint64;
#endif


static const bigtime_t kDefaultKDLRebootTimeout = 0;
static const int64 kMaxKDLRebootTimeoutSeconds = 24LL * 60 * 60;


static inline bool
kdl_is_panic_debugger_entry(const char* messagePrefix)
{
	return messagePrefix != NULL
		&& (strcmp(messagePrefix, "PANIC: ") == 0
			|| strcmp(messagePrefix, "Double Fault!") == 0);
}


static inline bool
_kdl_is_ascii_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}


static inline bigtime_t
parse_kdl_reboot_timeout(const char* value, bigtime_t defaultTimeout)
{
	if (value == NULL)
		return defaultTimeout;

	while (_kdl_is_ascii_space(*value))
		value++;

	if (*value < '0' || *value > '9')
		return defaultTimeout;

	int64 seconds = 0;
	while (*value >= '0' && *value <= '9') {
		int digit = *value - '0';
		if (seconds > (kMaxKDLRebootTimeoutSeconds - digit) / 10)
			seconds = kMaxKDLRebootTimeoutSeconds;
		else
			seconds = seconds * 10 + digit;
		value++;
	}

	while (_kdl_is_ascii_space(*value))
		value++;

	if (*value != '\0')
		return defaultTimeout;

	return seconds * 1000000LL;
}


class KdlInactivityTimer {
public:
	KdlInactivityTimer(bigtime_t timeout, bigtime_t startTime)
		:
		fTimeout(timeout),
		fLastTime(startTime),
		fElapsed(0)
	{
	}

	bool IsEnabled() const
	{
		return fTimeout > 0;
	}

	bigtime_t Timeout() const
	{
		return fTimeout;
	}

	bigtime_t Elapsed() const
	{
		return fElapsed;
	}

	int64 RemainingSeconds() const
	{
		if (fTimeout <= 0 || fElapsed >= fTimeout)
			return 0;

		uint64 remaining = (uint64)(fTimeout - fElapsed);
		return (int64)((remaining - 1) / 1000000ULL + 1);
	}

	bool AdvanceAndCheckExpired(bigtime_t now)
	{
		if (fTimeout <= 0)
			return false;

		if (now > fLastTime) {
			uint64 delta = (uint64)now - (uint64)fLastTime;
			uint64 remaining = (uint64)(fTimeout - fElapsed);
			if (delta >= remaining)
				fElapsed = fTimeout;
			else
				fElapsed += (bigtime_t)delta;
		}
		fLastTime = now;

		return fElapsed >= fTimeout;
	}

private:
	bigtime_t	fTimeout;
	bigtime_t	fLastTime;
	bigtime_t	fElapsed;
};


#endif	// _KERNEL_DEBUG_KDL_INACTIVITY_TIMER_H
