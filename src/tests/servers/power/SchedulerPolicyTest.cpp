/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>

#include "scheduler_policy.h"


static const int32_t kLowLatency = 0;
static const int32_t kPowerSaving = 1;
static int sFailures = 0;

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		sFailures++; \
	} \
} while (0)


struct SimulatedDaemon {
	bool		autoSwitchEnabled;
	bool		hasAC;
	bool		acOnline;
	bool		lidClosed;
	bool		closedHasAC;
	bool		closedACOnline;
	int32_t		savedPreLidMode;
	int32_t		currentMode;

	SimulatedDaemon(bool acPresent, bool initialACOnline,
		bool autoSwitch = true)
		:
		autoSwitchEnabled(autoSwitch),
		hasAC(acPresent),
		acOnline(initialACOnline),
		lidClosed(false),
		closedHasAC(false),
		closedACOnline(false),
		savedPreLidMode(-1),
		currentMode(kLowLatency)
	{
		if (hasAC)
			ApplyACMode();
	}

	void ApplyACMode()
	{
		if (power_scheduler_should_apply_ac(autoSwitchEnabled, hasAC,
				lidClosed)) {
			currentMode = power_scheduler_mode_for_ac(acOnline, kLowLatency,
				kPowerSaving);
		}
	}

	void OnACChange(bool online)
	{
		if (hasAC && online == acOnline)
			return;
		hasAC = true;
		acOnline = online;
		ApplyACMode();
	}

	void OnLidClose()
	{
		lidClosed = true;
		savedPreLidMode = currentMode;
		closedHasAC = hasAC;
		closedACOnline = hasAC && acOnline;
		currentMode = kPowerSaving;
	}

	void OnLidOpen()
	{
		lidClosed = false;
		bool changed = hasAC && (!closedHasAC || acOnline != closedACOnline);
		int32_t next = power_scheduler_mode_on_lid_open(autoSwitchEnabled,
			hasAC, acOnline, changed, savedPreLidMode, kLowLatency,
			kPowerSaving);
		savedPreLidMode = -1;
		if (next >= 0)
			currentMode = next;
	}
};


static void
test_ac_and_lid_transitions()
{
	SimulatedDaemon onBattery(true, false);
	CHECK(onBattery.currentMode == kPowerSaving);
	onBattery.OnACChange(true);
	CHECK(onBattery.currentMode == kLowLatency);
	onBattery.OnACChange(false);
	CHECK(onBattery.currentMode == kPowerSaving);

	SimulatedDaemon d1(true, true);
	CHECK(d1.currentMode == kLowLatency);
	d1.OnLidClose();
	d1.OnACChange(false);
	CHECK(d1.currentMode == kPowerSaving);
	d1.OnLidOpen();
	CHECK(d1.currentMode == kPowerSaving);

	SimulatedDaemon d2(true, false);
	d2.OnLidClose();
	d2.OnACChange(true);
	CHECK(d2.currentMode == kPowerSaving);
	d2.OnLidOpen();
	CHECK(d2.currentMode == kLowLatency);

	SimulatedDaemon d3(false, false);
	d3.OnLidClose();
	CHECK(d3.currentMode == kPowerSaving);
	d3.OnLidOpen();
	CHECK(d3.currentMode == kLowLatency);

	SimulatedDaemon d4(true, true, true);
	d4.currentMode = kPowerSaving;
	d4.OnLidClose();
	d4.OnLidOpen();
	CHECK(d4.currentMode == kPowerSaving);
}


static void
test_manual_override_and_prefs()
{
	SimulatedDaemon d(true, false, false);
	d.currentMode = kPowerSaving;
	d.OnACChange(true);
	CHECK(d.currentMode == kPowerSaving);
	d.currentMode = kLowLatency;
	d.OnACChange(false);
	CHECK(d.currentMode == kLowLatency);
	d.OnLidClose();
	d.OnACChange(true);
	d.OnLidOpen();
	CHECK(d.currentMode == kLowLatency);

	SimulatedDaemon defaultOff(true, false,
		!power_scheduler_is_manual_override(false, 0));
	CHECK(defaultOff.currentMode == kLowLatency);
	defaultOff.OnACChange(true);
	CHECK(defaultOff.currentMode == kLowLatency);
	defaultOff.OnACChange(false);
	CHECK(defaultOff.currentMode == kLowLatency);

	CHECK(power_scheduler_is_manual_override(false, 0));
	CHECK(power_scheduler_is_manual_override(false, 1));
	CHECK(!power_scheduler_is_manual_override(true, 0));
	CHECK(power_scheduler_is_manual_override(true, 1));
}


int
main()
{
	test_ac_and_lid_transitions();
	test_manual_override_and_prefs();
	if (sFailures != 0) {
		fprintf(stderr, "SchedulerPolicyTest: %d failure(s)\n", sFailures);
		return EXIT_FAILURE;
	}
	printf("SchedulerPolicyTest: all 2 test groups passed\n");
	return EXIT_SUCCESS;
}
