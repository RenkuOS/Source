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


/*!	When to start building the frame that is to be shown from the next
	retrace on: as late as the time a build takes, \a buildTime, and a
	\a margin allow, so that what changes until then is in that frame.
	\a lastRetrace is when the last retrace was seen. Without one, one that
	is more than 64 frames old (the guess of where the next one is gets
	worse), or when it is too late already, this is \a now: the frame is
	built at once, and waits for the retrace after next if it is not done in
	time.
*/
static inline int64_t
present_build_deadline(int64_t now, int64_t lastRetrace, int64_t interval,
	int64_t buildTime, int64_t margin)
{
	if (lastRetrace <= 0 || interval <= 0 || lastRetrace > now
		|| now - lastRetrace > 64 * interval) {
		return now;
	}

	int64_t deadline = present_next_deadline(now, lastRetrace, interval)
		- buildTime - margin;
	return deadline > now ? deadline : now;
}


/*!	The time a build is expected to take, after one that took \a buildTime:
	the slowest recent one, forgotten by an eighth each frame. It is at most
	\a limit, a frame: one that takes longer is built at once anyway, and a
	single very long build (a window opening on a big screen) would otherwise
	be remembered for many frames.
*/
static inline int64_t
present_build_estimate(int64_t estimate, int64_t buildTime, int64_t limit)
{
	int64_t decayed = estimate - estimate / 8;
	int64_t result = buildTime > decayed ? buildTime : decayed;
	return result < limit ? result : limit;
}


/*!	The refresh interval \a measured so far, with \a sample, the time between
	two retraces seen one after the other, taken in. Only a sample within an
	eighth of \a reference counts: a longer one spans frames that went
	unseen. \a measured is 0 until the first sample.
*/
static inline int64_t
present_measure_interval(int64_t measured, int64_t sample, int64_t reference)
{
	if (reference <= 0 || sample < reference - reference / 8
		|| sample > reference + reference / 8) {
		return measured;
	}
	if (measured <= 0)
		return sample;
	return measured + (sample - measured) / 8;
}


/*!	Whether a window held while its client redraws is to be shown as it is:
	after \a maxUpdating in one update (a client that hangs), or, with
	\a maxHeld, once it was held that long in updates one after the other,
	that is when an update began after the first frame that held it
	(\a heldSince). A single long update is only limited by \a maxUpdating.
*/
static inline bool
present_hold_expired(int64_t now, int64_t updatingSince, int64_t heldSince,
	int64_t maxHeld, int64_t maxUpdating)
{
	if (now - updatingSince > maxUpdating)
		return true;
	return maxHeld > 0 && updatingSince > heldSince
		&& now - heldSince >= maxHeld;
}


/*!	The measured interval while it belongs to the display mode, whose own
	interval is \a modeInterval: within an eighth of it, as a sample has to
	be. Otherwise 0: the mode changed (from 60 to 75 Hz, say), and the
	measurement starts again; its samples would be measured against the
	old interval and never count. Without a mode interval it is kept.
*/
static inline int64_t
present_interval_for_mode(int64_t measured, int64_t modeInterval)
{
	if (measured <= 0 || modeInterval <= 0)
		return measured;
	if (measured < modeInterval - modeInterval / 8
		|| measured > modeInterval + modeInterval / 8) {
		return 0;
	}
	return measured;
}


/*!	The refresh interval of a display mode from its timing, or 0 when the
	timing is unknown (zeroed, as when the mode can't be read) or out of the
	sane bounds.
*/
static inline int64_t
present_mode_interval(uint32_t hTotal, uint32_t vTotal, uint32_t pixelClock)
{
	uint64_t total = (uint64_t)hTotal * vTotal;
	if (total == 0 || pixelClock == 0)
		return 0;
	return present_sanitize_interval((int64_t)(total * 1000 / pixelClock), 0);
}


/*!	Computes the WaitForRetrace() timeout from the display refresh interval so
	the compositor waits reliably for a real hardware VBlank (including 59.94 Hz
	panels and IPC jitter) instead of spuriously timing out at 16.667 ms.
*/
static inline int64_t
present_retrace_timeout(int64_t reportedInterval, int64_t fallbackInterval)
{
	int64_t interval = present_sanitize_interval(reportedInterval,
		fallbackInterval);
	int64_t timeout = interval * 2 + 4000;
	if (timeout < 20000)
		timeout = 20000;
	if (timeout > 100000)
		timeout = 100000;
	return timeout;
}


/*!	Returns whether a compositor tick actually has work to present and should
	wait for vertical retrace before presenting. Empty wakeups must not wait
	on the retrace semaphore or they consume an idle token without submitting
	a frame to replenish it.
*/
static inline bool
present_should_wait_for_retrace(bool hasDesktopPresent, bool hasDirtyOverlays)
{
	return hasDesktopPresent || hasDirtyOverlays;
}


/*!	Since when a window is held in frames one after the other, now that it is
	held in \a frame: since \a heldSince if it was held in the frame before
	(or this one), \a heldFrame. Otherwise a frame in between showed it or
	left it out, and it is held since \a now.
*/
static inline int64_t
present_hold_since(int64_t now, int64_t heldSince, uint32_t frame,
	uint32_t heldFrame)
{
	if (heldSince > 0 && (uint32_t)(frame - heldFrame) <= 1)
		return heldSince;
	return now;
}


#endif	// PRESENT_PACING_H
