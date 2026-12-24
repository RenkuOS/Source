/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test for accelerant display suspend/resume state machine.
 * Build and run on Linux from the top of the tree:
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror \
 *     -Isrc/servers/app/drawing \
 *     src/tests/servers/app/DisplayPowerStateTest.cpp \
 *     -o /tmp/DisplayPowerStateTest && /tmp/DisplayPowerStateTest
 */


#include "DisplayPowerState.h"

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
TestHookPairRequirement()
{
	CHECK(!DisplayPowerState::HooksUsable(false, false));
	CHECK(!DisplayPowerState::HooksUsable(true, false));
	CHECK(!DisplayPowerState::HooksUsable(false, true));
	CHECK(DisplayPowerState::HooksUsable(true, true));
}


static void
TestNormalSuspendResumeCycle()
{
	DisplayPowerState state;

	CHECK(!state.ShouldResume());
	CHECK(state.ShouldSuspend());

	state.RecordSuspend(true, true);
	CHECK(state.IsSuspended());
	CHECK(!state.ShouldSuspend());
	CHECK(state.ShouldResume());

	bool restoreMode = state.RecordResume(true);
	CHECK(!state.IsSuspended());
	CHECK(restoreMode);
	CHECK(!state.ShouldResume());
	CHECK(state.ShouldSuspend());
}


static void
TestSuspendFailureLeavesActive()
{
	DisplayPowerState state;
	CHECK(state.ShouldSuspend());
	state.RecordSuspend(false, true);
	CHECK(!state.IsSuspended());
	CHECK(state.ShouldSuspend());
	CHECK(!state.ShouldResume());
}


static void
TestResumeFailureStaysSuspendedForRetry()
{
	DisplayPowerState state;
	state.RecordSuspend(true, true);
	CHECK(state.IsSuspended());

	// First resume fails -> stay suspended so caller can retry.
	CHECK(!state.RecordResume(false));
	CHECK(state.IsSuspended());
	CHECK(state.ShouldResume());

	// Retry succeeds -> transitions back to active and restores mode.
	CHECK(state.RecordResume(true));
	CHECK(!state.IsSuspended());
}


static void
TestNoModeRestoreIfNoActiveModeBeforeSuspend()
{
	DisplayPowerState state;
	state.RecordSuspend(true, false);
	CHECK(state.IsSuspended());
	CHECK(!state.RecordResume(true));
	CHECK(!state.IsSuspended());
}


int
main()
{
	TestHookPairRequirement();
	TestNormalSuspendResumeCycle();
	TestSuspendFailureLeavesActive();
	TestResumeFailureStaysSuspendedForRetry();
	TestNoModeRestoreIfNoActiveModeBeforeSuspend();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
