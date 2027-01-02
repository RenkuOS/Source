/*
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#ifndef __STDC_LIMIT_MACROS
#	define __STDC_LIMIT_MACROS
#endif

#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>

#include "../../../system/kernel/debug/kdl_inactivity_timer.h"


static void
test_default_timeout()
{
	assert(kDefaultKDLRebootTimeout == 0);
	assert(parse_kdl_reboot_timeout(NULL, kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout("", kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout("   ", kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout(NULL, 60LL * 1000 * 1000)
		== 60LL * 1000 * 1000);
}


static void
test_parse_valid_timeouts()
{
	assert(parse_kdl_reboot_timeout("0", kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout("000", kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout("  0  ", kDefaultKDLRebootTimeout) == 0);
	assert(parse_kdl_reboot_timeout("1", kDefaultKDLRebootTimeout)
		== 1LL * 1000 * 1000);
	assert(parse_kdl_reboot_timeout("0060", kDefaultKDLRebootTimeout)
		== 60LL * 1000 * 1000);
	assert(parse_kdl_reboot_timeout(" 120 ", kDefaultKDLRebootTimeout)
		== 120LL * 1000 * 1000);
	assert(parse_kdl_reboot_timeout("86400", kDefaultKDLRebootTimeout)
		== kMaxKDLRebootTimeoutSeconds * 1000000LL);
	// Very large values clamp to kMaxKDLRebootTimeoutSeconds without overflow
	assert(parse_kdl_reboot_timeout("999999999999999999999",
			kDefaultKDLRebootTimeout)
		== kMaxKDLRebootTimeoutSeconds * 1000000LL);
}


static void
test_parse_invalid_timeouts()
{
	const bigtime_t kFallback = 45LL * 1000 * 1000;
	assert(parse_kdl_reboot_timeout("-1", kFallback) == kFallback);
	assert(parse_kdl_reboot_timeout("abc", kFallback) == kFallback);
	assert(parse_kdl_reboot_timeout("60s", kFallback) == kFallback);
	assert(parse_kdl_reboot_timeout("10 20", kFallback) == kFallback);
	assert(parse_kdl_reboot_timeout("+10", kFallback) == kFallback);
	assert(parse_kdl_reboot_timeout("999999999999999999999abc", kFallback)
		== kFallback);
}


static void
test_timer_disabled()
{
	KdlInactivityTimer timer(0, 1000);
	assert(!timer.IsEnabled());
	assert(timer.RemainingSeconds() == 0);
	assert(!timer.AdvanceAndCheckExpired(1000));
	assert(!timer.AdvanceAndCheckExpired(1000 + 3600LL * 1000 * 1000));
	assert(timer.Elapsed() == 0);

	KdlInactivityTimer negativeTimer(-5, 1000);
	assert(!negativeTimer.IsEnabled());
	assert(!negativeTimer.AdvanceAndCheckExpired(1000000000LL));
}


static void
test_timer_expires_after_60s()
{
	const bigtime_t kTimeout = 60LL * 1000 * 1000;
	const bigtime_t kStart = 5000000LL;
	KdlInactivityTimer timer(kTimeout, kStart);
	assert(timer.IsEnabled());
	assert(timer.Timeout() == kTimeout);

	// 59.999999s is not yet expired
	assert(timer.RemainingSeconds() == 60);
	assert(!timer.AdvanceAndCheckExpired(kStart + 1));
	assert(timer.RemainingSeconds() == 60);
	assert(!timer.AdvanceAndCheckExpired(kStart + 1000000LL));
	assert(timer.RemainingSeconds() == 59);
	assert(!timer.AdvanceAndCheckExpired(kStart + 59999999LL));
	assert(timer.Elapsed() == 59999999LL);
	assert(timer.RemainingSeconds() == 1);

	// Exact 60.000000s triggers expiry
	assert(timer.AdvanceAndCheckExpired(kStart + 60000000LL));
	assert(timer.Elapsed() == 60000000LL);
	assert(timer.RemainingSeconds() == 0);

	// Subsequent calls stay saturated at timeout without overflow
	assert(timer.AdvanceAndCheckExpired(kStart + 120000000LL));
	assert(timer.Elapsed() == 60000000LL);
}


static void
test_timer_fresh_wait_after_activity()
{
	const bigtime_t kTimeout = 60LL * 1000 * 1000;
	KdlInactivityTimer firstWait(kTimeout, 1000000LL);

	// Advance 59s without input, then a keypress ends kgetc()
	assert(!firstWait.AdvanceAndCheckExpired(60000000LL));

	// Next kgetc() starts a fresh timer at the new timestamp
	KdlInactivityTimer nextWait(kTimeout, 60000000LL);
	assert(nextWait.Elapsed() == 0);

	// Another 59s should still not expire
	assert(!nextWait.AdvanceAndCheckExpired(119000000LL));

	// 1 more second reaches 60s since last key -> expires
	assert(nextWait.AdvanceAndCheckExpired(120000000LL));
}


static void
test_timer_handles_non_monotonic_and_frozen_clock()
{
	KdlInactivityTimer timer(10LL * 1000 * 1000, 100000000LL);

	// Frozen clock does not advance elapsed
	assert(!timer.AdvanceAndCheckExpired(100000000LL));
	assert(timer.Elapsed() == 0);

	// Advance 4s
	assert(!timer.AdvanceAndCheckExpired(104000000LL));
	assert(timer.Elapsed() == 4000000LL);

	// Backward clock jump does not underflow or falsely expire, and re-anchors
	assert(!timer.AdvanceAndCheckExpired(50000000LL));
	assert(timer.Elapsed() == 4000000LL);

	// 5s after re-anchor -> 9s total elapsed, still not expired
	assert(!timer.AdvanceAndCheckExpired(55000000LL));
	assert(timer.Elapsed() == 9000000LL);

	// 1 more second -> 10s total elapsed -> expires
	assert(timer.AdvanceAndCheckExpired(56000000LL));
	assert(timer.Elapsed() == 10000000LL);
}


static void
test_timer_no_signed_overflow_on_extreme_timestamps()
{
	KdlInactivityTimer timer(60LL * 1000 * 1000, INT64_MIN + 10);
	assert(timer.AdvanceAndCheckExpired(INT64_MAX - 10));
	assert(timer.Elapsed() == 60LL * 1000 * 1000);
}


static void
test_panic_entry_detection()
{
	assert(kdl_is_panic_debugger_entry("PANIC: "));
	assert(kdl_is_panic_debugger_entry("Double Fault!"));
	assert(!kdl_is_panic_debugger_entry(NULL));
	assert(!kdl_is_panic_debugger_entry(""));
	assert(!kdl_is_panic_debugger_entry("Keyboard Requested Halt."));
	assert(!kdl_is_panic_debugger_entry("USER: "));
	assert(!kdl_is_panic_debugger_entry("PANIC"));
}


int
main()
{
	test_default_timeout();
	test_parse_valid_timeouts();
	test_parse_invalid_timeouts();
	test_timer_disabled();
	test_timer_expires_after_60s();
	test_timer_fresh_wait_after_activity();
	test_timer_handles_non_monotonic_and_frozen_clock();
	test_timer_no_signed_overflow_on_extreme_timestamps();
	test_panic_entry_detection();
	printf("kdl_inactivity_timer_test: ALL PASSED\n");
	return 0;
}
