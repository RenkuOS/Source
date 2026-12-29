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


static void
TestHoldSinceSkippedFrames()
{
	const int64_t kMaxUpdating = 100000;
	const int64_t kMaxHeld = 3 * 16667;
	// Held in frames 10, 11 and 12: the run goes on.
	int64_t heldSince = present_hold_since(1000, 0, 10, 0);
	CHECK(heldSince == 1000);
	heldSince = present_hold_since(17667, heldSince, 11, 10);
	CHECK(heldSince == 1000);
	CHECK(present_hold_since(34333, heldSince, 12, 11) == 1000);
	// Held in frame 10, then left out of frames 11 to 14 (covered), while
	// the client ended that update and began another: held again in frame
	// 15, it is held since then, not shown half drawn at once.
	heldSince = present_hold_since(84000, 1000, 15, 10);
	CHECK(heldSince == 84000);
	CHECK(!present_hold_expired(84000, 80000, heldSince, kMaxHeld,
		kMaxUpdating));
	// The frame counter wraps.
	CHECK(present_hold_since(2000, 1000, 0, 0xffffffff) == 1000);
}


static void
TestModeInterval()
{
	// 1920x1080 at 60 Hz (2200 x 1125, 148.5 MHz), 640x480 at 59.94 Hz.
	CHECK(present_mode_interval(2200, 1125, 148500) == 16666);
	CHECK(present_mode_interval(800, 525, 25175) == 16683);
	// A mode that couldn't be read is zeroed: its interval is unknown, and
	// a measurement of a 75 Hz screen is kept rather than taken for one of
	// another mode.
	CHECK(present_mode_interval(0, 0, 0) == 0);
	CHECK(present_mode_interval(2200, 1125, 0) == 0);
	CHECK(present_interval_for_mode(13333,
		present_mode_interval(0, 0, 0)) == 13333);
	// Out of the sane bounds, without overflowing on the largest timing.
	CHECK(present_mode_interval(0xffff, 0xffff, 1) == 0);
}


static void
TestRetraceTimeout()
{
	const int64_t kFallback = 16667;
	// Two frames and 4 ms: 60 and 59.94 Hz, 30 Hz.
	CHECK(present_retrace_timeout(16667, kFallback) == 37334);
	CHECK(present_retrace_timeout(16683, kFallback) == 37366);
	CHECK(present_retrace_timeout(33333, kFallback) == 70666);
	// At least 20 ms on a fast screen, at most 100 ms on a slow one.
	CHECK(present_retrace_timeout(6944, kFallback) == 20000);
	CHECK(present_retrace_timeout(1000000, kFallback) == 100000);
	// Not a sane interval: as at 60 Hz.
	CHECK(present_retrace_timeout(0, kFallback) == 37334);
}


/*!	Runs 60 frames as Compositor::_Run() builds them, with damage 1 ms after
	each retrace and builds of 1 ms; the thread wakes \a snoozeLate late from
	the snooze before a build, and \a retraceLate late after a retrace. The
	build estimate is taken from when the build was due, as _Run() does, or,
	with \a fromStart, from when it started.
	Returns how many frames were shown a retrace later than built for.
*/
static int
SimulateMissedFrames(int64_t snoozeLate, int64_t retraceLate,
	bool fromStart = false)
{
	const int64_t kInterval = 16667;
	int64_t retrace = 100000;
	int64_t seen = retrace + retraceLate;
	int64_t buildTime = 1000;
	int missed = 0;
	for (int i = 0; i < 60; i++) {
		int64_t now = seen + 1000;
		int64_t buildAt = present_build_deadline(now, seen, kInterval,
			buildTime, 2000);
		int64_t start = now;
		if (buildAt > now)
			start = buildAt + snoozeLate;
		int64_t end = start + 1000;
		buildTime = present_build_estimate(buildTime,
			end - (fromStart ? start : buildAt), kInterval);

		int64_t shown = present_next_deadline(end, retrace, kInterval);
		if (shown > present_next_deadline(now, retrace, kInterval))
			missed++;
		retrace = shown;
		seen = retrace + retraceLate;
	}
	return missed;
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


static void
TestLateWake()
{
	CHECK(SimulateMissedFrames(0, 0) == 0);
	// The thread wakes 3 ms late from the snooze, as under load. Taken from
	// the start of the build, the estimate never sees that, and every frame
	// built late misses its retrace; taken from when the build was due, only
	// the first one does.
	CHECK(SimulateMissedFrames(3000, 0, true) == 60);
	CHECK(SimulateMissedFrames(3000, 0) == 1);
	// Not covered: a late wake after the retrace makes the retrace seen late,
	// so the next one is expected late as well, and the build is planned
	// that much too late. The estimate doesn't see it; with a steady 3 ms,
	// every frame built late misses (60 of 60 here). On a Raspberry Pi 4 such
	// late wakes came and went, even with 8 threads at the compositor's
	// priority.
}


/*!	Runs Compositor::_Run()'s frames of a wobble that is as good as at rest,
	where nothing is presented: each is built when due, \a late after that, and
	followed by a snooze until the next retrace is expected.
	Returns how many there are in 60 refreshes.
*/
static int
SimulateEmptyFrames(int64_t interval, int64_t buildTime, int64_t late)
{
	const int64_t kLastRetrace = 100000;
	int64_t now = kLastRetrace + 1;
	int frames = 0;
	while (now < kLastRetrace + 60 * interval) {
		now = present_build_deadline(now, kLastRetrace, interval, buildTime,
			2000) + late;
		now = present_next_deadline(now, kLastRetrace, interval) + late;
		frames++;
	}
	return frames;
}


static void
TestEmptyFramesKeepTheRate()
{
	// One in each refresh, not one in two, and none run through at once.
	CHECK(SimulateEmptyFrames(16667, 1000, 0) == 60);
	CHECK(SimulateEmptyFrames(16667, 5000, 500) == 60);
	CHECK(SimulateEmptyFrames(6944, 1000, 100) == 60);
	CHECK(SimulateEmptyFrames(33333, 5000, 500) == 60);
	// The estimate is a whole frame: built at once, and still paced.
	CHECK(SimulateEmptyFrames(16667, 16667, 100) == 60);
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
	TestBuildDeadline();
	TestBuildEstimate();
	TestMeasureInterval();
	TestMeasureAfterModeChange();
	TestHoldExpired();
	TestHoldSinceSkippedFrames();
	TestModeInterval();
	TestRetraceTimeout();
	TestLateWake();
	TestEmptyFramesKeepTheRate();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
