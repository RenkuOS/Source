/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host and target unit tests for power_daemon battery alert policy.
 */

#include <stdio.h>
#include <string.h>

#include "battery_alert_policy.h"

static int sFailures = 0;

#define CHECK(c) do { if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
	sFailures++; } } while (0)

static BatteryReading
mk(uint32_t st, uint32_t cap, uint32_t full, uint32_t rate,
	uint32_t unit = 0, uint32_t volt = 11400, uint32_t designCap = 0)
{
	BatteryReading r = { st, rate, cap, full, designCap ? designCap : full,
		unit, volt, volt };
	return r;
}

static AggregateBatteryStatus
st(uint32_t state, uint32_t cap, uint32_t full, uint32_t rate,
	ACPowerStatus ac = kACStatusOffline)
{
	BatteryReading r = mk(state, cap, full, rate);
	return aggregate_battery_readings(&r, 1, ac);
}

static AggregateBatteryStatus
disc(uint32_t cap, uint32_t rate, ACPowerStatus ac = kACStatusOffline)
{
	return st(kBatteryStateDischarging, cap, 10000, rate, ac);
}

static void
test_discharge_retry_and_separate_time_percent_latches()
{
	BatteryAlertTracker t;
	AggregateBatteryStatus s = disc(5000, 3000);
	CHECK(s.hasBattery && s.discharging && !s.charging && s.percent == 50);
	CHECK(s.hasValidTime && s.timeRemainingSeconds == 6000);
	CHECK(t.Update(s) == kBatteryAlertNone);
	CHECK(t.Update(disc(1600, 2000)) == kBatteryAlertNone);
	CHECK(t.Update(disc(1500, 2000)) == kBatteryAlertLow);
	CHECK(t.Update(disc(1400, 2000)) == kBatteryAlertNone);
	CHECK(t.Update(disc(500, 2000)) == kBatteryAlertCritical);
	CHECK(t.Update(disc(0, 2000)) == kBatteryAlertNone);

	// Boot below threshold fires percentage alert on sample 1 & retries
	BatteryAlertTracker boot;
	s = disc(1000, 2000);
	CHECK(boot.Evaluate(s) == kBatteryAlertLow && boot.Evaluate(s) == kBatteryAlertLow);
	boot.MarkNotified(kBatteryAlertLow);
	CHECK(boot.Evaluate(s) == kBatteryAlertNone);
	BatteryAlertTracker crit;
	CHECK(crit.Update(disc(400, 1500)) == kBatteryAlertCritical);
	CHECK(crit.Update(disc(600, 1500)) == kBatteryAlertNone);

	// Low by time at 25% must NOT silence crossing 15%; Critical by time at
	// 12% must NOT silence crossing 5%.
	BatteryAlertTracker sep;
	CHECK(sep.Update(disc(2500, 5200)) == kBatteryAlertNone);
	CHECK(sep.Update(disc(2500, 5200)) == kBatteryAlertNone);
	CHECK(sep.Update(disc(2500, 5200)) == kBatteryAlertLow);
	CHECK(sep.Update(disc(1600, 1000)) == kBatteryAlertNone);
	CHECK(sep.Update(disc(1500, 1000)) == kBatteryAlertLow);
	CHECK(sep.Update(disc(1400, 1000)) == kBatteryAlertNone);

	BatteryAlertTracker sepC;
	CHECK(sepC.Update(disc(1200, 1000)) == kBatteryAlertLow);
	for (int i = 0; i < 4; ++i)
		sepC.Update(disc(1200, 9000));
	CHECK(sepC.HasNotifiedCritical());
	CHECK(sepC.Update(disc(600, 500)) == kBatteryAlertNone);
	CHECK(sepC.Update(disc(500, 500)) == kBatteryAlertCritical);
}

static void
test_not_charging_ac_resets_and_stale_ac_override()
{
	const uint32_t nc = kBatteryStateNotCharging;
	const uint32_t ch = kBatteryStateCharging;
	BatteryAlertTracker t;

	// BATTERY_NOT_CHARGING (rate==0) must NOT clear latches on offline/unknown AC
	CHECK(t.Update(disc(1200, 2000, kACStatusOffline)) == kBatteryAlertLow);
	CHECK(t.Update(st(nc, 1200, 10000, 0, kACStatusOffline)) == kBatteryAlertNone);
	CHECK(t.Update(disc(1200, 2000, kACStatusOffline)) == kBatteryAlertNone);
	CHECK(t.Update(st(nc, 1200, 10000, 0, kACStatusUnknown)) == kBatteryAlertNone);
	CHECK(t.Update(disc(1200, 2000, kACStatusUnknown)) == kBatteryAlertNone);

	// Always-rate-0 battery alerts offline; unknown AC (axp288) stays quiet
	BatteryAlertTracker zero;
	AggregateBatteryStatus z80 = st(nc, 8000, 10000, 0);
	CHECK(z80.discharging && !z80.hasValidTime && zero.Update(z80) == kBatteryAlertNone);
	CHECK(zero.Update(st(nc, 1200, 10000, 0)) == kBatteryAlertLow);
	CHECK(zero.Update(st(nc, 400, 10000, 0)) == kBatteryAlertCritical);
	BatteryAlertTracker axp;
	CHECK(axp.Update(st(nc, 1000, 10000, 0, kACStatusUnknown)) == kBatteryAlertNone);

	// Plugging in AC with 1 transient DISCHARGING reading -> no alert; next
	// CHARGING/NOT_CHARGING reading clears latches cleanly
	CHECK(t.Update(disc(1200, 2000, kACStatusOnline)) == kBatteryAlertNone);
	CHECK(t.Update(st(nc, 1200, 10000, 0, kACStatusOnline)) == kBatteryAlertNone);
	CHECK(!t.HasNotifiedLow() && !t.HasNotifiedCritical());
	CHECK(t.Update(disc(1200, 2000)) == kBatteryAlertLow);
	CHECK(t.Update(st(ch, 400, 10000, 3000, kACStatusUnknown)) == kBatteryAlertNone);
	CHECK(!t.HasNotifiedLow() && t.Update(disc(400, 2000)) == kBatteryAlertCritical);

	// Stale acOnline or weak charger: 3 consecutive DISCHARGING samples win
	BatteryAlertTracker stale;
	CHECK(stale.Update(disc(1400, 2000, kACStatusOnline)) == kBatteryAlertNone);
	CHECK(stale.Update(disc(1400, 2000, kACStatusOnline)) == kBatteryAlertNone);
	CHECK(stale.Update(disc(1400, 2000, kACStatusOnline)) == kBatteryAlertLow);
	CHECK(stale.Update(disc(500, 2000, kACStatusOnline)) == kBatteryAlertCritical);
}

static void
test_rate_warmup_smoothing_and_hysteresis()
{
	// First sample after unplugging AC ignores remaining time (spike safe)
	BatteryAlertTracker warm;
	CHECK(warm.Update(st(kBatteryStateCharging, 2500, 10000, 3000, kACStatusOnline))
		== kBatteryAlertNone);
	AggregateBatteryStatus p1 = disc(2500, 8000);
	CHECK(warm.Evaluate(p1) == kBatteryAlertNone && !p1.hasValidTime);
	CHECK(warm.Update(disc(2500, 2000)) == kBatteryAlertNone);
	AggregateBatteryStatus p3 = disc(2500, 2000);
	CHECK(warm.Evaluate(p3) == kBatteryAlertNone && p3.hasValidTime);
	CHECK(p3.timeRemainingSeconds > kBatteryLowTimeSeconds);

	// Sustained load fires Low on sample 3; 29 min <-> 36 min swings never repeat
	BatteryAlertTracker osc;
	CHECK(osc.Update(disc(2500, 5200)) == kBatteryAlertNone);
	CHECK(osc.Update(disc(2500, 5200)) == kBatteryAlertNone);
	CHECK(osc.Update(disc(2500, 5200)) == kBatteryAlertLow);
	for (int i = 0; i < 6; ++i)
		CHECK(osc.Update(disc(2500, 4100)) == kBatteryAlertNone);
	for (int i = 0; i < 6; ++i)
		CHECK(osc.Update(disc(2500, 5200)) == kBatteryAlertNone);

	// Percentage hysteresis: 15% -> 17% -> 15% silent; 15% -> 20% resets
	BatteryAlertTracker hyst;
	AggregateBatteryStatus r15 = disc(1500, 1000);
	CHECK(hyst.Update(r15) == kBatteryAlertLow);
	CHECK(hyst.Update(disc(1700, 1000)) == kBatteryAlertNone);
	CHECK(hyst.Update(r15) == kBatteryAlertNone);
	CHECK(hyst.Update(disc(2000, 1000)) == kBatteryAlertNone);
	CHECK(hyst.Update(r15) == kBatteryAlertLow);
}

static void
test_aggregation_fallbacks_and_formatting()
{
	const uint32_t ds = kBatteryStateDischarging;
	const uint32_t cr = kBatteryStateCritical;
	BatteryAlertTracker t;
	CHECK(t.Update(st(ds | cr, 1200, 10000, 1000)) == kBatteryAlertCritical);
	CHECK(t.Update(st(kBatteryStateCharging | cr, 300, 10000, 2000))
		== kBatteryAlertNone);

	// Fallback to designCapacity when lastFullCharge is unknown or 0
	BatteryReading fb[2] = {
		mk(ds, 1200, kAcpiBatteryUnknown, 1000, 0, 11400, 10000),
		mk(ds, 1200, 0, 1000, 0, 11400, 10000)
	};
	CHECK(aggregate_battery_readings(&fb[0], 1, kACStatusOffline).percent == 12);
	CHECK(aggregate_battery_readings(&fb[1], 1, kACStatusOffline).percent == 12);

	// Dual battery + mixed mW/mA with and without known voltage
	BatteryReading dual[2] = { mk(ds | cr, 0, 10000, 2000), mk(0, 8000, 10000, 0) };
	AggregateBatteryStatus s = aggregate_battery_readings(dual, 2, kACStatusOffline);
	CHECK(s.validBatteryCount == 2 && s.discharging && !s.criticalState && s.percent == 40);
	dual[1] = mk(ds | cr, 300, 10000, 1000);
	CHECK(aggregate_battery_readings(dual, 2, kACStatusOffline).criticalState);

	BatteryReading mOk[2] = {
		mk(ds, 10000, 20000, 5000, kAcpiBatteryUnitMW, 10000),
		mk(ds, 1000, 2000, 500, kAcpiBatteryUnitMA, 10000)
	};
	s = aggregate_battery_readings(mOk, 2, kACStatusOffline);
	CHECK(s.validBatteryCount == 2 && s.percent == 50 && s.timeRemainingSeconds == 7200);
	mOk[1] = mk(ds, 1000, 2000, 500, kAcpiBatteryUnitMA, 0);
	s = aggregate_battery_readings(mOk, 2, kACStatusOffline);
	CHECK(s.validBatteryCount == 1 && s.percent == 50 && s.timeRemainingSeconds == 7200);

	BatteryReading bad[2] = {
		mk(ds, 500, 0, 1000, 0, 11400, 0),
		mk(ds, kAcpiBatteryUnknown, 10000, 1000)
	};
	CHECK(!aggregate_battery_readings(bad, 2, kACStatusOffline).hasBattery);
	CHECK(st(ds, 5050, 5000, 1000).percent == 100);

	AggregateBatteryStatus lowS = disc(1400, 3500);
	lowS.timeRemainingSeconds = 24 * 60;
	CHECK(next_battery_poll_interval_us(lowS, true) == kBatteryPollPendingDeliveryUs);
	CHECK(next_battery_poll_interval_us(lowS, false) == kBatteryPollLowUs);
	CHECK(next_battery_poll_interval_us(disc(8000, 2000), false) == kBatteryPollNormalUs);

	char title[64], body[256];
	format_battery_alert(kBatteryAlertLow, lowS, title, sizeof(title), body, sizeof(body));
	CHECK(strcmp(title, "Battery Low") == 0 && strstr(body, "14%") && strstr(body, "24 min"));
	lowS.percent = 5;
	lowS.timeRemainingSeconds = 45;
	format_battery_alert(kBatteryAlertCritical, lowS, title, sizeof(title), body, sizeof(body));
	CHECK(strcmp(title, "Battery Critical") == 0 && strstr(body, "< 1 min"));
}

int
main()
{
	test_discharge_retry_and_separate_time_percent_latches();
	test_not_charging_ac_resets_and_stale_ac_override();
	test_rate_warmup_smoothing_and_hysteresis();
	test_aggregation_fallbacks_and_formatting();
	if (sFailures > 0) {
		fprintf(stderr, "%d test(s) failed.\n", sFailures);
		return 1;
	}
	printf("All BatteryAlertPolicy tests passed.\n");
	return 0;
}
