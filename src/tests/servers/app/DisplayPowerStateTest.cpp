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
	CHECK(!display_power_hooks_usable(false, false));
	CHECK(!display_power_hooks_usable(true, false));
	CHECK(!display_power_hooks_usable(false, true));
	CHECK(display_power_hooks_usable(true, true));
}


static void
TestNormalSuspendResumeCycle()
{
	display_power_state st = { false, false };

	CHECK(!display_power_should_resume(&st));
	CHECK(display_power_should_suspend(&st));

	display_power_record_suspend(&st, true, true);
	CHECK(st.suspended);
	CHECK(!display_power_should_suspend(&st));
	CHECK(display_power_should_resume(&st));

	bool restoreMode = display_power_record_resume(&st, true);
	CHECK(!st.suspended);
	CHECK(restoreMode);
	CHECK(!display_power_should_resume(&st));
	CHECK(display_power_should_suspend(&st));
}


static void
TestSuspendFailureLeavesActive()
{
	display_power_state st = { false, false };
	CHECK(display_power_should_suspend(&st));
	display_power_record_suspend(&st, false, true);
	CHECK(!st.suspended);
	CHECK(display_power_should_suspend(&st));
	CHECK(!display_power_should_resume(&st));
}


static void
TestResumeFailureStaysSuspendedForRetry()
{
	display_power_state st = { false, false };
	display_power_record_suspend(&st, true, true);
	CHECK(st.suspended);

	// First resume fails -> stay suspended so caller can retry.
	CHECK(!display_power_record_resume(&st, false));
	CHECK(st.suspended);
	CHECK(display_power_should_resume(&st));

	// Retry succeeds -> transitions back to active and restores mode.
	CHECK(display_power_record_resume(&st, true));
	CHECK(!st.suspended);
}


static void
TestNoModeRestoreIfNoActiveModeBeforeSuspend()
{
	display_power_state st = { false, false };
	display_power_record_suspend(&st, true, false);
	CHECK(st.suspended);
	CHECK(!display_power_record_resume(&st, true));
	CHECK(!st.suspended);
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
