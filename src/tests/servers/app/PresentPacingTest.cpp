/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test for accelerant present feedback pacing logic. Build and run
 * on Linux from the top of the tree:
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror \
 *     -Isrc/servers/app/drawing \
 *     src/tests/servers/app/PresentPacingTest.cpp \
 *     -o /tmp/PresentPacingTest && /tmp/PresentPacingTest
 */


#include "PresentPacing.h"

#include <stdio.h>


static int sFailures = 0;
static int sChecks = 0;


#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
			sFailures++; \
		} \
	} while (false)


static void
TestStructSizeValidation()
{
	CHECK(!present_feedback_size_valid(0, 32));
	CHECK(!present_feedback_size_valid(16, 32));
	CHECK(present_feedback_size_valid(32, 32));
	CHECK(present_feedback_size_valid(48, 32));
}


static void
TestSanitizeInterval()
{
	const int64_t kFallback = 16667;
	CHECK(present_sanitize_interval(0, kFallback) == kFallback);
	CHECK(present_sanitize_interval(-5000, kFallback) == kFallback);
	CHECK(present_sanitize_interval(500, kFallback) == kFallback);
	CHECK(present_sanitize_interval(2000000, kFallback) == kFallback);
	CHECK(present_sanitize_interval(20000, kFallback) == 20000);
	CHECK(present_sanitize_interval(8333, kFallback) == 8333);
	CHECK(present_sanitize_interval(RENKU_PRESENT_INTERVAL_MIN_US, kFallback)
		== RENKU_PRESENT_INTERVAL_MIN_US);
	CHECK(present_sanitize_interval(RENKU_PRESENT_INTERVAL_MAX_US, kFallback)
		== RENKU_PRESENT_INTERVAL_MAX_US);
}


static void
TestPhaseLockedDeadlineWithinOneInterval()
{
	// Flip at t=100000, interval=20000, now=105000 -> next flip at 120000.
	CHECK(present_next_deadline(105000, 100000, 20000) == 120000);
	// Exact flip timestamp -> advance one full interval.
	CHECK(present_next_deadline(100000, 100000, 20000) == 120000);
}


static void
TestPhaseLockedDeadlineAfterIdleOrMissedFrames()
{
	// Flip at t=100000, interval=20000, now=175000 (3.75 intervals later) -> 180000.
	CHECK(present_next_deadline(175000, 100000, 20000) == 180000);
	// Exactly on a later multiple: now=160000 -> 180000.
	CHECK(present_next_deadline(160000, 100000, 20000) == 180000);
}


static void
TestFallbackWhenFlipTimeInvalidOrFuture()
{
	CHECK(present_next_deadline(105000, 0, 16667) == 121667);
	CHECK(present_next_deadline(105000, -100, 16667) == 121667);
	// Clock skew / future flip_time -> fall back to now + interval.
	CHECK(present_next_deadline(105000, 200000, 16667) == 121667);
}


static void
TestZeroIntervalSafe()
{
	CHECK(present_next_deadline(105000, 100000, 0) == 105000);
	CHECK(present_next_deadline(105000, 100000, -10) == 105000);
}


static void
TestRetraceTimeoutCoversVblankMargin()
{
	const int64_t kFallback = 16667;
	// 60 Hz / 59.94 Hz must wait comfortably past 1 full VBlank + IPC jitter
	// so WaitForRetrace never times out 0.3 ms before a real hardware vblank.
	int64_t t60 = present_retrace_timeout(16667, kFallback);
	CHECK(t60 >= 35000 && t60 <= 100000);
	int64_t t5994 = present_retrace_timeout(16683, kFallback);
	CHECK(t5994 >= 35000 && t5994 <= 100000);
	// 120 Hz scales down while keeping >= 20 ms jitter margin.
	int64_t t120 = present_retrace_timeout(8333, kFallback);
	CHECK(t120 >= 20000 && t120 < t60);
	// 30 Hz scales up cleanly without exceeding 100 ms upper bound.
	int64_t t30 = present_retrace_timeout(33333, kFallback);
	CHECK(t30 >= 66666 && t30 <= 100000);
	// Invalid / zero / extreme values fall back safely.
	CHECK(present_retrace_timeout(0, kFallback) == t60);
	CHECK(present_retrace_timeout(-1, kFallback) == t60);
	CHECK(present_retrace_timeout(500000, kFallback) == 100000);
}


static void
TestEmptyFrameSkipsRetraceWait()
{
	// Empty wakeups (no desktop damage and no dirty overlays) must not consume
	// the accelerant retrace semaphore without submitting a frame.
	CHECK(!present_should_wait_for_retrace(false, false));
	CHECK(present_should_wait_for_retrace(true, false));
	CHECK(present_should_wait_for_retrace(false, true));
	CHECK(present_should_wait_for_retrace(true, true));
}


int
main()
{
	TestStructSizeValidation();
	TestSanitizeInterval();
	TestPhaseLockedDeadlineWithinOneInterval();
	TestPhaseLockedDeadlineAfterIdleOrMissedFrames();
	TestFallbackWhenFlipTimeInvalidOrFuture();
	TestZeroIntervalSafe();
	TestRetraceTimeoutCoversVblankMargin();
	TestEmptyFrameSkipsRetraceWait();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
