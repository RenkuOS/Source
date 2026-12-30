/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BATTERY_ALERT_POLICY_H
#define _BATTERY_ALERT_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Bitmask values matching headers/private/device/power_managment.h
static const uint32_t kBatteryStateDischarging = 0x01;
static const uint32_t kBatteryStateCharging = 0x02;
static const uint32_t kBatteryStateCritical = 0x04;
static const uint32_t kBatteryStateNotCharging = 0x08;
static const uint32_t kAcpiBatteryUnitMW = 0;
static const uint32_t kAcpiBatteryUnitMA = 1;
static const uint32_t kAcpiBatteryUnknown = 0xffffffffU;

// Alert thresholds, hysteresis, smoothing, and poll intervals
static const int32_t kBatteryLowPercent = 15;
static const int32_t kBatteryCriticalPercent = 5;
static const int32_t kBatteryHysteresisPercent = 3;
static const int64_t kBatteryLowTimeSeconds = 30 * 60;
static const int64_t kBatteryCriticalTimeSeconds = 10 * 60;
static const int64_t kBatteryTimeHysteresisSeconds = 5 * 60;
static const int64_t kBatteryMaxValidTimeSeconds = 100 * 3600;
static const size_t kBatteryRateWindowSize = 5;
static const size_t kBatteryMinRateSamples = 3;
static const size_t kBatteryACOverrideSamples = 3;
static const int64_t kBatteryPollNormalUs = 15 * 1000000LL;
static const int64_t kBatteryPollLowUs = 5 * 1000000LL;
static const int64_t kBatteryPollPendingDeliveryUs = 2 * 1000000LL;

enum ACPowerStatus { kACStatusUnknown = -1, kACStatusOffline = 0, kACStatusOnline = 1 };
enum BatteryAlertLevel { kBatteryAlertNone = 0, kBatteryAlertLow = 1, kBatteryAlertCritical = 2 };

struct BatteryReading {
	uint32_t state, currentRate, capacity, lastFullCharge;
	uint32_t designCapacity, powerUnit, voltage, designVoltage;
};

struct AggregateBatteryStatus {
	bool		hasBattery;
	bool		discharging;
	bool		batteryDischarging;
	bool		charging;
	bool		acOnline;
	bool		criticalState;
	uint32_t	validBatteryCount;
	int32_t		percent;
	uint64_t	totalCapacity;
	uint64_t	totalRate;
	bool		hasValidTime;
	int64_t		timeRemainingSeconds;
};

inline uint32_t
effective_full_capacity(const BatteryReading& r)
{
	if (r.lastFullCharge != 0 && r.lastFullCharge != kAcpiBatteryUnknown)
		return r.lastFullCharge;
	if (r.designCapacity != 0 && r.designCapacity != kAcpiBatteryUnknown)
		return r.designCapacity;
	return 0;
}

inline void
compute_battery_time(uint64_t capacity, uint64_t rate,
	bool& hasValidTime, int64_t& timeRemainingSeconds)
{
	hasValidTime = false;
	timeRemainingSeconds = -1;
	if (rate == 0 || capacity > (~(uint64_t)0ULL) / 3600ULL)
		return;
	uint64_t secs = (capacity * 3600ULL) / rate;
	if (secs <= (uint64_t)kBatteryMaxValidTimeSeconds) {
		hasValidTime = true;
		timeRemainingSeconds = (int64_t)secs;
	}
}

inline AggregateBatteryStatus
aggregate_battery_readings(const BatteryReading* readings, size_t count,
	ACPowerStatus acStatus = kACStatusUnknown)
{
	AggregateBatteryStatus result;
	memset(&result, 0, sizeof(result));
	result.acOnline = (acStatus == kACStatusOnline);
	result.timeRemainingSeconds = -1;
	if (readings == NULL || count == 0)
		return result;

	bool sawMW = false, sawMA = false;
	for (size_t i = 0; i < count; ++i) {
		if (effective_full_capacity(readings[i]) == 0
			|| readings[i].capacity == kAcpiBatteryUnknown)
			continue;
		if (readings[i].powerUnit == kAcpiBatteryUnitMA)
			sawMA = true;
		else
			sawMW = true;
	}
	const bool normalizeToMW = sawMW && sawMA;

	uint64_t totalCapacity = 0, totalFull = 0, totalRate = 0;
	bool anyDischarging = false, anyCharging = false, anyNotCharging = false;
	bool allCritical = true;

	for (size_t i = 0; i < count; ++i) {
		const BatteryReading& r = readings[i];
		uint64_t full = effective_full_capacity(r);
		if (full == 0 || r.capacity == kAcpiBatteryUnknown)
			continue;

		uint64_t cap = r.capacity <= full ? r.capacity : full;
		uint64_t rate = r.currentRate != kAcpiBatteryUnknown ? r.currentRate : 0;

		if (normalizeToMW && r.powerUnit == kAcpiBatteryUnitMA) {
			uint64_t mv = (r.designVoltage != 0 && r.designVoltage != kAcpiBatteryUnknown)
				? r.designVoltage
				: ((r.voltage != 0 && r.voltage != kAcpiBatteryUnknown) ? r.voltage : 0);
			// Skip mA batteries with unknown voltage rather than mixing units.
			if (mv == 0)
				continue;
			full = (full * mv) / 1000ULL;
			cap = (cap * mv) / 1000ULL;
			rate = (rate * mv) / 1000ULL;
		}
		if (full == 0)
			continue;

		result.validBatteryCount++;
		totalCapacity += cap;
		totalFull += full;
		totalRate += rate;
		if ((r.state & kBatteryStateDischarging) != 0)
			anyDischarging = true;
		if ((r.state & kBatteryStateCharging) != 0)
			anyCharging = true;
		if ((r.state & kBatteryStateNotCharging) != 0)
			anyNotCharging = true;
		if ((r.state & kBatteryStateCritical) == 0)
			allCritical = false;
	}

	if (result.validBatteryCount == 0 || totalFull == 0)
		return result;

	result.hasBattery = true;
	result.charging = anyCharging;
	result.batteryDischarging = anyDischarging && !anyCharging;
	// acpi_battery converts discharging+rate==0 to BATTERY_NOT_CHARGING; when
	// AC is offline that still represents discharging with unknown runtime.
	result.discharging = !result.acOnline && !anyCharging
		&& (anyDischarging || (acStatus == kACStatusOffline && anyNotCharging));
	result.criticalState = allCritical;
	result.totalCapacity = totalCapacity;
	result.totalRate = totalRate;

	uint64_t pct = (totalCapacity * 100ULL + (totalFull / 2ULL)) / totalFull;
	result.percent = (int32_t)(pct > 100ULL ? 100ULL : pct);
	if (result.discharging)
		compute_battery_time(totalCapacity, totalRate, result.hasValidTime,
			result.timeRemainingSeconds);
	return result;
}

class BatteryAlertTracker {
public:
	BatteryAlertTracker()
		:
		fNotifiedMask(0),
		fPendingMask(0),
		fLowTimeAlertPercent(0),
		fCritTimeAlertPercent(0),
		fLastPercent(0),
		fDischargingOnACCount(0),
		fRateIndex(0),
		fRateCount(0),
		fLastBatteryCount(0)
	{
	}

	BatteryAlertLevel Evaluate(AggregateBatteryStatus& status)
	{
		fPendingMask = 0;
		if (!status.hasBattery) {
			fDischargingOnACCount = 0;
			_ResetRateHistory();
			return kBatteryAlertNone;
		}

		// Sustained BATTERY_DISCHARGING with non-zero rate overrides a stale
		// or weak-charger acOnline state after kBatteryACOverrideSamples polls,
		// while skipping transient plug-in transitions.
		if (status.acOnline && !status.charging && status.batteryDischarging
			&& status.totalRate > 0) {
			if (fDischargingOnACCount < kBatteryACOverrideSamples)
				fDischargingOnACCount++;
			if (fDischargingOnACCount >= kBatteryACOverrideSamples)
				status.discharging = true;
			else
				return kBatteryAlertNone;
		} else {
			fDischargingOnACCount = 0;
			if (status.charging || status.acOnline) {
				fNotifiedMask = 0;
				fLowTimeAlertPercent = 0;
				fCritTimeAlertPercent = 0;
				_ResetRateHistory();
				return kBatteryAlertNone;
			}
		}
		if (!status.discharging)
			return kBatteryAlertNone;

		_ApplyRateSmoothing(status);
		fLastPercent = status.percent;

		// Track percentage and time latches independently so a time-based alert
		// never suppresses crossing 15% or 5%, and time swings alone never reset.
		if (!status.criticalState
			&& status.percent > kBatteryCriticalPercent + kBatteryHysteresisPercent)
			fNotifiedMask &= ~kLatchCritPercent;
		if (_ShouldResetTimeLatch(status, fCritTimeAlertPercent,
				kBatteryCriticalPercent, kBatteryCriticalTimeSeconds)) {
			fNotifiedMask &= ~kLatchCritTime;
			fCritTimeAlertPercent = 0;
		}
		if (!status.criticalState
			&& status.percent > kBatteryLowPercent + kBatteryHysteresisPercent)
			fNotifiedMask &= ~kLatchLowPercent;
		if (_ShouldResetTimeLatch(status, fLowTimeAlertPercent,
				kBatteryLowPercent, kBatteryLowTimeSeconds)) {
			fNotifiedMask &= ~kLatchLowTime;
			fLowTimeAlertPercent = 0;
		}

		uint32_t critTriggers = 0;
		if (status.criticalState || status.percent <= kBatteryCriticalPercent)
			critTriggers |= kLatchCritPercent | kLatchCritTime;
		if (status.hasValidTime
			&& status.timeRemainingSeconds <= kBatteryCriticalTimeSeconds)
			critTriggers |= kLatchCritTime;

		uint32_t lowTriggers = 0;
		if (status.percent <= kBatteryLowPercent)
			lowTriggers |= kLatchLowPercent | kLatchLowTime;
		if (status.hasValidTime
			&& status.timeRemainingSeconds <= kBatteryLowTimeSeconds)
			lowTriggers |= kLatchLowTime;

		if (critTriggers != 0) {
			if ((critTriggers & ~fNotifiedMask) == 0)
				return kBatteryAlertNone;
			fPendingMask = critTriggers | lowTriggers;
			return kBatteryAlertCritical;
		}
		if ((lowTriggers & ~fNotifiedMask) != 0) {
			fPendingMask = lowTriggers;
			return kBatteryAlertLow;
		}
		return kBatteryAlertNone;
	}

	void MarkNotified(BatteryAlertLevel level)
	{
		if (level == kBatteryAlertNone)
			return;
		if ((fPendingMask & kLatchCritTime) != 0 && (fNotifiedMask & kLatchCritTime) == 0)
			fCritTimeAlertPercent = fLastPercent;
		if ((fPendingMask & kLatchLowTime) != 0 && (fNotifiedMask & kLatchLowTime) == 0)
			fLowTimeAlertPercent = fLastPercent;
		fNotifiedMask |= fPendingMask;
		fPendingMask = 0;
	}

	BatteryAlertLevel Update(AggregateBatteryStatus status)
	{
		BatteryAlertLevel alert = Evaluate(status);
		MarkNotified(alert);
		return alert;
	}

	bool HasNotifiedLow() const
	{
		return (fNotifiedMask & (kLatchLowPercent | kLatchLowTime)) != 0;
	}

	bool HasNotifiedCritical() const
	{
		return (fNotifiedMask & (kLatchCritPercent | kLatchCritTime)) != 0;
	}

private:
	enum {
		kLatchLowPercent = 0x01,
		kLatchLowTime = 0x02,
		kLatchCritPercent = 0x04,
		kLatchCritTime = 0x08
	};

	static bool _ShouldResetTimeLatch(const AggregateBatteryStatus& status,
		int32_t alertPercent, int32_t thresholdPercent, int64_t thresholdSecs)
	{
		int32_t floor = (alertPercent > thresholdPercent
			? alertPercent : thresholdPercent) + kBatteryHysteresisPercent;
		return !status.criticalState && status.percent > floor
			&& (!status.hasValidTime
				|| status.timeRemainingSeconds > thresholdSecs + kBatteryTimeHysteresisSeconds);
	}

	void _ResetRateHistory()
	{
		fRateIndex = 0;
		fRateCount = 0;
		fLastBatteryCount = 0;
	}

	void _ApplyRateSmoothing(AggregateBatteryStatus& status)
	{
		if (status.validBatteryCount != fLastBatteryCount) {
			fRateIndex = 0;
			fRateCount = 0;
			fLastBatteryCount = status.validBatteryCount;
		}
		status.hasValidTime = false;
		status.timeRemainingSeconds = -1;
		if (status.totalRate == 0)
			return;

		fRateSamples[fRateIndex] = status.totalRate;
		fRateIndex = (fRateIndex + 1) % kBatteryRateWindowSize;
		if (fRateCount < kBatteryRateWindowSize)
			fRateCount++;
		if (fRateCount < kBatteryMinRateSamples)
			return;

		uint64_t rateSum = 0;
		for (size_t i = 0; i < fRateCount; ++i)
			rateSum += fRateSamples[i];
		compute_battery_time(status.totalCapacity, rateSum / fRateCount,
			status.hasValidTime, status.timeRemainingSeconds);
	}

	uint32_t	fNotifiedMask;
	uint32_t	fPendingMask;
	int32_t		fLowTimeAlertPercent;
	int32_t		fCritTimeAlertPercent;
	int32_t		fLastPercent;
	size_t		fDischargingOnACCount;
	uint64_t	fRateSamples[kBatteryRateWindowSize];
	size_t		fRateIndex;
	size_t		fRateCount;
	uint32_t	fLastBatteryCount;
};

inline void
format_battery_alert(BatteryAlertLevel level, const AggregateBatteryStatus& status,
	char* titleOut, size_t titleSize, char* bodyOut, size_t bodySize)
{
	if (titleOut != NULL && titleSize > 0) {
		snprintf(titleOut, titleSize, "%s",
			level == kBatteryAlertCritical ? "Battery Critical" : "Battery Low");
	}
	if (bodyOut == NULL || bodySize == 0)
		return;

	char timeText[48];
	timeText[0] = '\0';
	if (status.hasValidTime && status.timeRemainingSeconds >= 0) {
		if (status.timeRemainingSeconds < 60) {
			snprintf(timeText, sizeof(timeText), " (< 1 min)");
		} else {
			int64_t mins = (status.timeRemainingSeconds + 30) / 60;
			if (mins >= 60) {
				snprintf(timeText, sizeof(timeText), " (%lld h %02lld min)",
					(long long)(mins / 60), (long long)(mins % 60));
			} else {
				snprintf(timeText, sizeof(timeText), " (%lld min)", (long long)mins);
			}
		}
	}
	snprintf(bodyOut, bodySize, "%d%% remaining%s. %s", (int)status.percent, timeText,
		level == kBatteryAlertCritical
			? "Save your work and plug in your charger immediately."
			: "Plug in your charger soon.");
}

inline int64_t
next_battery_poll_interval_us(const AggregateBatteryStatus& status, bool deliveryPending)
{
	if (deliveryPending)
		return kBatteryPollPendingDeliveryUs;
	if (status.hasBattery && status.discharging
		&& (status.criticalState || status.percent <= kBatteryLowPercent
			|| (status.hasValidTime && status.timeRemainingSeconds <= kBatteryLowTimeSeconds)))
		return kBatteryPollLowUs;
	return kBatteryPollNormalUs;
}

#endif // _BATTERY_ALERT_POLICY_H
