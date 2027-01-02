/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _POWER_SCHEDULER_POLICY_H
#define _POWER_SCHEDULER_POLICY_H


#include <stdint.h>


static inline int32_t
power_scheduler_mode_for_ac(bool acOnline, int32_t lowLatencyMode,
	int32_t powerSavingMode)
{
	return acOnline ? lowLatencyMode : powerSavingMode;
}


static inline bool
power_scheduler_should_apply_ac(bool autoSwitchEnabled, bool hasACStatus,
	bool lidLowPowerActive)
{
	return autoSwitchEnabled && hasACStatus && !lidLowPowerActive;
}


static inline int32_t
power_scheduler_mode_on_lid_open(bool autoSwitchEnabled, bool hasACStatus,
	bool acOnline, bool acChangedWhileClosed, int32_t savedPreLidMode,
	int32_t lowLatencyMode, int32_t powerSavingMode)
{
	if (autoSwitchEnabled && hasACStatus && acChangedWhileClosed) {
		return power_scheduler_mode_for_ac(acOnline, lowLatencyMode,
			powerSavingMode);
	}
	return savedPreLidMode;
}


static inline bool
power_scheduler_is_manual_override(bool hasManualFlag, int32_t manualFlag)
{
	// Automatic switching is opt-in: treat missing scheduler_mode_manual
	// (fresh install or pre-upgrade prefs) as manual until enabled.
	if (!hasManualFlag)
		return true;
	return manualFlag != 0;
}


#endif // _POWER_SCHEDULER_POLICY_H
