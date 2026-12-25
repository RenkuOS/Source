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
TestBuildDeadline()
{
	// Retrace seen at 100000, 16667 a frame, builds take 5000, 2000 margin:
	// built at 100000 + 16667 - 7000.
	CHECK(present_build_deadline(106000, 100000, 16667, 5000, 2000) == 109667);
	// Too late already: built at once, as without a deadline.
	CHECK(present_build_deadline(110000, 100000, 16667, 5000, 2000) == 110000);
	// A build longer than a frame: at once.
	CHECK(present_build_deadline(101000, 100000, 16667, 20000, 2000)
		== 101000);
	// After frames without a build, for the retrace that comes next.
	CHECK(present_build_deadline(140000, 100000, 16667, 5000, 2000)
		== 100000 + 3 * 16667 - 7000);
	// No retrace seen, one in the future, one too long ago, no interval.
	CHECK(present_build_deadline(106000, 0, 16667, 5000, 2000) == 106000);
	CHECK(present_build_deadline(106000, 200000, 16667, 5000, 2000) == 106000);
	CHECK(present_build_deadline(100000 + 65 * 16667, 100000, 16667, 5000,
		2000) == 100000 + 65 * 16667);
	CHECK(present_build_deadline(106000, 100000, 0, 5000, 2000) == 106000);
}


static void
TestBuildEstimate()
{
	// A slower build is taken at once, a faster one only slowly.
	CHECK(present_build_estimate(0, 5000, 16667) == 5000);
	CHECK(present_build_estimate(5000, 8000, 16667) == 8000);
	CHECK(present_build_estimate(8000, 1000, 16667) == 7000);
	int64_t estimate = 8000;
	for (int i = 0; i < 32; i++)
		estimate = present_build_estimate(estimate, 1000, 16667);
	CHECK(estimate >= 1000 && estimate < 1100);
	// Never more than a frame: after a 50 ms build, 1 ms ones bring the
	// build back before the retrace within five frames (here 6 ms after it,
	// when the copy to the screen is done).
	estimate = present_build_estimate(0, 50000, 16667);
	CHECK(estimate == 16667);
	for (int i = 0; i < 5; i++)
		estimate = present_build_estimate(estimate, 1000, 16667);
	CHECK(present_build_deadline(106000, 100000, 16667, estimate, 2000)
		> 106000);
}


static void
TestMeasureInterval()
{
	// The first sample near the reference is taken as it is.
	CHECK(present_measure_interval(0, 16680, 16667) == 16680);
	// Later ones move it by an eighth of the difference.
	CHECK(present_measure_interval(16680, 16600, 16680) == 16670);
	// Samples spanning missed frames, or far off, don't count.
	CHECK(present_measure_interval(16680, 33360, 16680) == 16680);
	CHECK(present_measure_interval(16680, 10000, 16680) == 16680);
	CHECK(present_measure_interval(0, 33333, 16667) == 0);
	// Without a reference nothing is measured.
	CHECK(present_measure_interval(0, 16667, 0) == 0);
	// A 59.94 Hz mode converges from a 60 Hz guess.
	int64_t measured = 0;
	for (int i = 0; i < 100; i++)
		measured = present_measure_interval(measured, 16683, 16667);
	CHECK(measured == 16683);
}


static void
TestMeasureAfterModeChange()
{
	// A measurement of the mode in use is kept, also a bit off its timing.
	CHECK(present_interval_for_mode(16683, 16667) == 16683);
	CHECK(present_interval_for_mode(16667, 16683) == 16667);
	// Without a measurement, or a mode interval, nothing changes.
	CHECK(present_interval_for_mode(0, 13333) == 0);
	CHECK(present_interval_for_mode(16667, 0) == 16667);

	// From 60 to 75 Hz: against the old interval, every 13.3 ms sample is
	// ignored, so the measurement would stay at 16.7 ms.
	int64_t measured = 16667;
	for (int i = 0; i < 100; i++)
		measured = present_measure_interval(measured, 13333, measured);
	CHECK(measured == 16667);
	// Checked against the new mode, it is dropped and measured again.
	measured = present_interval_for_mode(measured, 13333);
	CHECK(measured == 0);
	for (int i = 0; i < 100; i++) {
		int64_t reference = measured > 0 ? measured : 13333;
		measured = present_measure_interval(measured, 13340, reference);
	}
	CHECK(measured == 13340);
	// And back to 60 Hz.
	CHECK(present_interval_for_mode(measured, 16667) == 0);
}


static void
TestHoldExpired()
{
	const int64_t kMaxUpdating = 100000;
	const int64_t kMaxHeld = 3 * 16667;
	// One update of 60 ms, first held 1 ms in: held until it is done, up
	// to the 100 ms limit, also at 144 Hz.
	CHECK(!present_hold_expired(61000, 0, 1000, kMaxHeld, kMaxUpdating));
	CHECK(!present_hold_expired(61000, 0, 1000, 3 * 6944, kMaxUpdating));
	CHECK(present_hold_expired(100001, 0, 1000, kMaxHeld, kMaxUpdating));
	// Updates one after the other, the last begun after the first hold:
	// shown after three frames.
	CHECK(!present_hold_expired(50000, 40000, 1000, kMaxHeld, kMaxUpdating));
	CHECK(present_hold_expired(51001, 40000, 1000, kMaxHeld, kMaxUpdating));
	// Without a cap only the 100 ms limit counts.
	CHECK(!present_hold_expired(90000, 40000, 1000, 0, kMaxUpdating));
	CHECK(present_hold_expired(140001, 40000, 1000, 0, kMaxUpdating));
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
	TestBuildDeadline();
	TestBuildEstimate();
	TestMeasureInterval();
	TestMeasureAfterModeChange();
	TestHoldExpired();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
