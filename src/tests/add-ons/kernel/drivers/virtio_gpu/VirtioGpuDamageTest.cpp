/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test for the virtio_gpu update thread's refresh decision. Build
 * and run on Linux from the top of the tree:
 *
 *   D=src/add-ons/kernel/drivers/graphics/virtio
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror -I$D \
 *     src/tests/add-ons/kernel/drivers/virtio_gpu/VirtioGpuDamageTest.cpp \
 *     -o /tmp/VirtioGpuDamageTest && /tmp/VirtioGpuDamageTest
 */


#include "virtio_gpu_damage.h"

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
TestRefreshesEveryTickWhileReportingIsIncomplete()
{
	// app_server doesn't report, or someone else writes the frame buffer:
	// keep copying it whole, as before.
	virtio_gpu_damage_state state = { 0, true };
	CHECK(virtio_gpu_should_refresh(false, 0, &state));
	CHECK(virtio_gpu_should_refresh(false, 0, &state));
	CHECK(virtio_gpu_should_refresh(false, 5, &state));
}


static void
TestSkipsIdleTicksWhileReportingIsComplete()
{
	virtio_gpu_damage_state state = { 7, true };
	CHECK(!virtio_gpu_should_refresh(true, 7, &state));
	CHECK(!virtio_gpu_should_refresh(true, 7, &state));
}


static void
TestRefreshesOncePerReportedChange()
{
	virtio_gpu_damage_state state = { 7, true };
	CHECK(virtio_gpu_should_refresh(true, 8, &state));
	CHECK(!virtio_gpu_should_refresh(true, 8, &state));
}


static void
TestCoalescesReportsBetweenTicks()
{
	virtio_gpu_damage_state state = { 7, true };
	CHECK(virtio_gpu_should_refresh(true, 12, &state));
	CHECK(!virtio_gpu_should_refresh(true, 12, &state));
}


static void
TestSequenceWrapAroundIsAChange()
{
	virtio_gpu_damage_state state = { INT32_MAX, true };
	CHECK(virtio_gpu_should_refresh(true, INT32_MIN, &state));
	CHECK(!virtio_gpu_should_refresh(true, INT32_MIN, &state));
}


static void
TestRefreshResumesWhenReportingStops()
{
	// An application took the screen: refresh again on the next tick, even
	// though nothing was reported.
	virtio_gpu_damage_state state = { 3, true };
	CHECK(!virtio_gpu_should_refresh(true, 3, &state));
	CHECK(virtio_gpu_should_refresh(false, 3, &state));
	CHECK(virtio_gpu_should_refresh(false, 3, &state));
}


static void
TestRefreshesOnceWhenReportingBecomesComplete()
{
	// An application that drew to the frame buffer itself may have done so
	// after the last copy: copy once more before relying on reports.
	virtio_gpu_damage_state state = {};
	CHECK(virtio_gpu_should_refresh(false, 4, &state));
	CHECK(virtio_gpu_should_refresh(true, 4, &state));
	CHECK(!virtio_gpu_should_refresh(true, 4, &state));
	CHECK(virtio_gpu_should_refresh(true, 5, &state));
}


int
main()
{
	TestRefreshesEveryTickWhileReportingIsIncomplete();
	TestSkipsIdleTicksWhileReportingIsComplete();
	TestRefreshesOncePerReportedChange();
	TestCoalescesReportsBetweenTicks();
	TestSequenceWrapAroundIsAChange();
	TestRefreshResumesWhenReportingStops();
	TestRefreshesOnceWhenReportingBecomesComplete();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
