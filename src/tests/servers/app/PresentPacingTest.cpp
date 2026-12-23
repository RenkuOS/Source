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


int
main()
{
	TestStructSizeValidation();
	TestSanitizeInterval();
	TestPhaseLockedDeadlineWithinOneInterval();
	TestPhaseLockedDeadlineAfterIdleOrMissedFrames();
	TestFallbackWhenFlipTimeInvalidOrFuture();
	TestZeroIntervalSafe();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
