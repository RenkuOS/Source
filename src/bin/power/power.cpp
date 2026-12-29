/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	power: reports AC adapter, batteries, thermal zones and CPU idle time,
	once or as a series of samples (human readable or CSV), to measure the
	effect of power management changes.
*/


#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <new>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Directory.h>
#include <Entry.h>
#include <Path.h>
#include <StorageDefs.h>
#include <String.h>

#include <OS.h>
#include <scheduler.h>

#include <power_managment.h>

#include "intel_energy.h"
#include "intel_energy_logic.h"


// Device directories published by the power drivers. Each one contains one
// node per instance, e.g. /dev/power/acpi_battery/0.
static const char* const kBatteryDirectory = "/dev/power/acpi_battery";
static const char* const kACDirectory = "/dev/power/acpi_ac";

// Every thermal driver publishes its own directory, e.g.
// /dev/power/acpi_thermal or /dev/power/pch_thermal, with the text interface
// of acpi_thermal. ACPI thermal zones come first, so the CSV temperature
// stays the same on machines that have them.
static const char* const kPowerDirectory = "/dev/power";
static const char* const kThermalSuffix = "_thermal";
static const char* const kFirstThermalDriver = "acpi_thermal";

static const int kMaxBatteries = 4;
static const int kMaxThermalZones = 16;
static const int kMaxThermalDrivers = 8;
static const int kMaxACAdapters = 2;
static const int kMaxDevices = 16;

static int sBatteryFDs[kMaxBatteries];
static int sBatteryCount = 0;
static int sThermalFDs[kMaxThermalZones];
static BString sThermalDrivers[kMaxThermalZones];
static int sThermalCount = 0;
static int sACFDs[kMaxACAdapters];
static int sACCount = 0;
static int sIntelEnergyFD = -1;

static volatile sig_atomic_t sInterrupted = 0;


struct BatteryState {
	acpi_battery_info			info;
	acpi_extended_battery_info	extended;
	bool						hasExtended;
	acpi_battery_charge_thresholds	thresholds;
	bool						hasThresholds;
	status_t					status;
};


static void
handle_signal(int /*signal*/)
{
	sInterrupted = 1;
}


static void
usage()
{
	printf("Usage: power [options]\n"
		"Reports battery, AC adapter, thermal and CPU idle state.\n"
		"\n"
		"Options:\n"
		"  -c, --csv               write samples as CSV (implies -i)\n"
		"  -i, --interval SECONDS  sample interval in seconds (default 2)\n"
		"  -n, --count COUNT       number of samples (default: until "
			"interrupted)\n"
		"  -h, --help              show this help\n"
		"\n"
		"Without options, power prints the current state once.\n");
}


/*!	Device nodes are named after their instance number: these are ordered by
	value, so that "10" comes after "9". Other names are ordered as text.
*/
static bool
name_comes_after(const BString& name, const BString& other)
{
	char* nameEnd;
	char* otherEnd;
	unsigned long number = strtoul(name.String(), &nameEnd, 10);
	unsigned long otherNumber = strtoul(other.String(), &otherEnd, 10);
	if (name.Length() > 0 && *nameEnd == '\0' && other.Length() > 0
		&& *otherEnd == '\0' && number != otherNumber) {
		return number > otherNumber;
	}

	return name > other;
}


static void
sort_names(BString* names, int count)
{
	for (int index = 1; index < count; index++) {
		BString value = names[index];
		int position = index - 1;
		while (position >= 0 && name_comes_after(names[position], value)) {
			names[position + 1] = names[position];
			position--;
		}
		names[position + 1] = value;
	}
}


/*!	Opens the device nodes in \a directoryPath, after the \a count ones
	already in \a fds.
*/
static void
open_devices_in(const char* directoryPath, int* fds, int maxCount, int& count)
{
	BDirectory directory(directoryPath);
	if (directory.InitCheck() != B_OK)
		return;

	BString names[kMaxDevices];
	int nameCount = 0;

	BEntry entry;
	while (nameCount < kMaxDevices && directory.GetNextEntry(&entry) == B_OK) {
		if (entry.IsDirectory())
			continue;

		char name[B_FILE_NAME_LENGTH];
		if (entry.GetName(name) != B_OK)
			continue;

		names[nameCount] = name;
		nameCount++;
	}

	// Sort the names so that instance numbers stay stable between runs; the
	// directory iteration order is not defined.
	sort_names(names, nameCount);

	for (int index = 0; index < nameCount && count < maxCount; index++) {
		BPath path(directoryPath, names[index].String());
		int fd = open(path.Path(), O_RDONLY);
		if (fd >= 0)
			fds[count++] = fd;
	}
}


static void
open_thermal_devices()
{
	BDirectory directory(kPowerDirectory);
	if (directory.InitCheck() != B_OK)
		return;

	BString drivers[kMaxThermalDrivers];
	int driverCount = 0;

	BEntry entry;
	while (driverCount < kMaxThermalDrivers
		&& directory.GetNextEntry(&entry) == B_OK) {
		char name[B_FILE_NAME_LENGTH];
		if (!entry.IsDirectory() || entry.GetName(name) != B_OK)
			continue;

		BString driver(name);
		if (!driver.EndsWith(kThermalSuffix))
			continue;
		drivers[driverCount++] = driver;
	}

	sort_names(drivers, driverCount);
	for (int index = 1; index < driverCount; index++) {
		if (drivers[index] == kFirstThermalDriver) {
			BString first = drivers[index];
			for (int position = index; position > 0; position--)
				drivers[position] = drivers[position - 1];
			drivers[0] = first;
			break;
		}
	}

	for (int index = 0; index < driverCount; index++) {
		BPath path(kPowerDirectory, drivers[index].String());
		int first = sThermalCount;
		open_devices_in(path.Path(), sThermalFDs, kMaxThermalZones,
			sThermalCount);
		for (int zone = first; zone < sThermalCount; zone++)
			sThermalDrivers[zone] = drivers[index];
	}
}


static void
open_devices()
{
	sBatteryCount = 0;
	sThermalCount = 0;
	sACCount = 0;

	open_devices_in(kBatteryDirectory, sBatteryFDs, kMaxBatteries,
		sBatteryCount);
	open_thermal_devices();
	open_devices_in(kACDirectory, sACFDs, kMaxACAdapters, sACCount);
	sIntelEnergyFD = open(INTEL_ENERGY_DEVICE, O_RDONLY);
}


static void
close_devices()
{
	for (int index = 0; index < sBatteryCount; index++)
		close(sBatteryFDs[index]);
	for (int index = 0; index < sThermalCount; index++)
		close(sThermalFDs[index]);
	for (int index = 0; index < sACCount; index++)
		close(sACFDs[index]);
	if (sIntelEnergyFD >= 0) {
		close(sIntelEnergyFD);
		sIntelEnergyFD = -1;
	}
}


struct IntelEnergyDelta {
	bool		valid;
	uint32		flags;
	uint32		pkgMw;
	uint32		coresMw;
	uint32		gpuMw;
	uint32		dramMw;
	uint32		pkgC2Tenths;
	uint32		pkgC3Tenths;
	uint32		pkgC6Tenths;
	uint32		pkgC7Tenths;
	uint32		pkgC8Tenths;
	uint32		pkgC10Tenths;
	uint32		coreC3Tenths;
	uint32		coreC6Tenths;
	uint32		coreC7Tenths;
};


static bool
read_intel_energy(intel_energy_sample& sample)
{
	if (sIntelEnergyFD < 0)
		return false;

	memset(&sample, 0, sizeof(sample));
	return ioctl(sIntelEnergyFD, INTEL_ENERGY_GET_SAMPLE, &sample,
		sizeof(sample)) == 0;
}


static uint32
average_core_residency_tenths(const uint64* before, const uint64* after,
	const uint64* beforeTsc, const uint64* afterTsc, uint32 cpuCount)
{
	if (cpuCount == 0)
		return 0;

	uint32 sum = 0;
	uint32 valid = 0;
	for (uint32 i = 0; i < cpuCount; i++) {
		if (afterTsc[i] <= beforeTsc[i])
			continue;
		uint64 tscDelta = afterTsc[i] - beforeTsc[i];
		uint64 stateDelta = after[i] >= before[i] ? after[i] - before[i] : 0;
		sum += intel_energy_residency_tenths(stateDelta, tscDelta);
		valid++;
	}

	return valid > 0 ? (sum + valid / 2) / valid : 0;
}


static IntelEnergyDelta
compute_intel_energy_delta(const intel_energy_sample& before,
	const intel_energy_sample& after, bigtime_t elapsedUs)
{
	IntelEnergyDelta out;
	memset(&out, 0, sizeof(out));

	if (elapsedUs <= 0 || after.energy_unit_nj == 0)
		return out;

	out.valid = true;
	out.flags = after.flags;
	uint64 elapsed = (uint64)elapsedUs;

	out.pkgMw = intel_energy_power_mw(
		intel_energy_delta_u32(before.package_energy, after.package_energy),
		after.energy_unit_nj, elapsed);
	out.coresMw = intel_energy_power_mw(
		intel_energy_delta_u32(before.cores_energy, after.cores_energy),
		after.energy_unit_nj, elapsed);
	if ((after.flags & INTEL_ENERGY_HAS_PP1) != 0) {
		out.gpuMw = intel_energy_power_mw(
			intel_energy_delta_u32(before.gpu_energy, after.gpu_energy),
			after.energy_unit_nj, elapsed);
	}
	if ((after.flags & INTEL_ENERGY_HAS_DRAM) != 0) {
		out.dramMw = intel_energy_power_mw(
			intel_energy_delta_u32(before.dram_energy, after.dram_energy),
			after.energy_unit_nj, elapsed);
	}

	uint64 pkgTsc = after.package_tsc > before.package_tsc
		? after.package_tsc - before.package_tsc : 0;
	if (pkgTsc > 0) {
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C2) != 0
			&& after.package_c2 >= before.package_c2) {
			out.pkgC2Tenths = intel_energy_residency_tenths(
				after.package_c2 - before.package_c2, pkgTsc);
		}
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C3) != 0
			&& after.package_c3 >= before.package_c3) {
			out.pkgC3Tenths = intel_energy_residency_tenths(
				after.package_c3 - before.package_c3, pkgTsc);
		}
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C6) != 0
			&& after.package_c6 >= before.package_c6) {
			out.pkgC6Tenths = intel_energy_residency_tenths(
				after.package_c6 - before.package_c6, pkgTsc);
		}
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C7) != 0
			&& after.package_c7 >= before.package_c7) {
			out.pkgC7Tenths = intel_energy_residency_tenths(
				after.package_c7 - before.package_c7, pkgTsc);
		}
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C8) != 0
			&& after.package_c8 >= before.package_c8) {
			out.pkgC8Tenths = intel_energy_residency_tenths(
				after.package_c8 - before.package_c8, pkgTsc);
		}
		if ((after.flags & INTEL_ENERGY_HAS_PKG_C10) != 0
			&& after.package_c10 >= before.package_c10) {
			out.pkgC10Tenths = intel_energy_residency_tenths(
				after.package_c10 - before.package_c10, pkgTsc);
		}
	}

	uint32 cpus = after.cpu_count < before.cpu_count
		? after.cpu_count : before.cpu_count;
	if (cpus > INTEL_ENERGY_MAX_CPUS)
		cpus = INTEL_ENERGY_MAX_CPUS;

	if ((after.flags & INTEL_ENERGY_HAS_CORE_C3) != 0) {
		out.coreC3Tenths = average_core_residency_tenths(before.core_c3,
			after.core_c3, before.core_tsc, after.core_tsc, cpus);
	}
	if ((after.flags & INTEL_ENERGY_HAS_CORE_C6) != 0) {
		out.coreC6Tenths = average_core_residency_tenths(before.core_c6,
			after.core_c6, before.core_tsc, after.core_tsc, cpus);
	}
	if ((after.flags & INTEL_ENERGY_HAS_CORE_C7) != 0) {
		out.coreC7Tenths = average_core_residency_tenths(before.core_c7,
			after.core_c7, before.core_tsc, after.core_tsc, cpus);
	}

	return out;
}


static status_t
read_battery(int fd, BatteryState& battery)
{
	battery.hasExtended = false;
	battery.hasThresholds = false;
	battery.status = B_ERROR;

	if (ioctl(fd, GET_EXTENDED_BATTERY_INFO, &battery.extended,
			sizeof(acpi_extended_battery_info)) == 0)
		battery.hasExtended = true;

	if (ioctl(fd, GET_BATTERY_CHARGE_THRESHOLDS, &battery.thresholds,
			sizeof(acpi_battery_charge_thresholds)) == 0)
		battery.hasThresholds = true;

	if (ioctl(fd, GET_BATTERY_INFO, &battery.info,
			sizeof(acpi_battery_info)) != 0) {
		battery.status = errno;
		return battery.status;
	}

	battery.status = B_OK;
	return B_OK;
}


// Returns 1 when the adapter is online, 0 when it is offline and -1 when the
// state could not be read.
static int
read_ac(int fd)
{
	uint8 status = 0;
	ssize_t bytesRead = pread(fd, &status, sizeof(status), 0);
	if (bytesRead != (ssize_t)sizeof(status))
		return -1;

	return status != 0 ? 1 : 0;
}


static bool
parse_temperature(const char* text, const char* label, float& value)
{
	const char* position = strstr(text, label);
	if (position == NULL)
		return false;

	position += strlen(label);

	char* end = NULL;
	value = strtof(position, &end);
	return end != position;
}


static bool
read_thermal(int fd, float& current, float& critical)
{
	// The driver only returns its text when read from position 0.
	char buffer[512];
	ssize_t bytesRead = pread(fd, buffer, sizeof(buffer) - 1, 0);
	if (bytesRead <= 0)
		return false;

	buffer[bytesRead] = '\0';

	if (!parse_temperature(buffer, "Current Temperature:", current))
		return false;
	// not every sensor has one (amd_thermal)
	if (!parse_temperature(buffer, "Critical Temperature:", critical))
		critical = 0.0f;

	// A zone without a working _TMP reports a wrapped negative value.
	return current > -50.0f && current < 200.0f;
}


static status_t
read_cpus(cpu_info*& infos, uint32& count, bigtime_t& wallTime)
{
	system_info systemInfo;
	status_t status = get_system_info(&systemInfo);
	if (status != B_OK)
		return status;

	infos = new(std::nothrow) cpu_info[systemInfo.cpu_count];
	if (infos == NULL)
		return B_NO_MEMORY;

	status = get_cpu_info(0, systemInfo.cpu_count, infos);
	if (status != B_OK) {
		delete[] infos;
		infos = NULL;
		return status;
	}

	count = systemInfo.cpu_count;
	wallTime = system_time();
	return B_OK;
}


static double
idle_percent(const cpu_info& previous, const cpu_info& current,
	bigtime_t previousTime, bigtime_t currentTime)
{
	bigtime_t active = current.active_time - previous.active_time;
	bigtime_t wall = currentTime - previousTime;
	if (wall <= 0 || active < 0)
		return 0.0;

	double percent = 100.0 - 100.0 * (double)active / (double)wall;
	if (percent < 0.0)
		return 0.0;
	if (percent > 100.0)
		return 100.0;

	return percent;
}


static double
average_frequency(const cpu_info* infos, uint32 count)
{
	if (count == 0)
		return 0.0;

	uint64 total = 0;
	for (uint32 index = 0; index < count; index++)
		total += infos[index].current_frequency;

	return (double)total / count / 1000000.0;
}


static const char*
battery_state_name(uint32 state)
{
	if ((state & BATTERY_CRITICAL_STATE) != 0)
		return "critical";
	if ((state & BATTERY_CHARGING) != 0)
		return "charging";
	if ((state & BATTERY_DISCHARGING) != 0)
		return "discharging";
	if ((state & BATTERY_NOT_CHARGING) != 0)
		return "not charging";

	return "idle";
}


static bool
battery_reports_ma(const BatteryState& battery)
{
	return battery.hasExtended
		&& battery.extended.power_unit == ACPI_BATTERY_UNIT_MA;
}


// Returns the battery rate in mW, converting from mA when the firmware
// reports in current units, or -1 when the rate is unknown.
static double
battery_rate_mw(const BatteryState& battery)
{
	if (battery.info.current_rate == UINT32_MAX)
		return -1;

	if (battery_reports_ma(battery)) {
		if (battery.info.voltage == 0 || battery.info.voltage == UINT32_MAX)
			return -1;
		return (double)battery.info.current_rate * battery.info.voltage
			/ 1000.0;
	}

	return battery.info.current_rate;
}


static bool
capacity_known(uint32 value)
{
	return value != 0 && value != UINT32_MAX;
}


// ACPI reports an absent battery with unknown values. Some firmware (the
// empty second slot of a ThinkPad X270) still reports a remaining capacity
// of 0, but never a full charge or design capacity: a battery that is
// there has at least one of them.
static bool
battery_present(const BatteryState& battery)
{
	if (battery.status != B_OK)
		return false;
	if (battery.hasExtended) {
		return capacity_known(battery.extended.last_full_charge)
			|| capacity_known(battery.extended.design_capacity);
	}
	return battery.info.capacity != UINT32_MAX;
}


static uint32
battery_full_charge(const BatteryState& battery)
{
	if (!battery.hasExtended)
		return 0;
	if (capacity_known(battery.extended.last_full_charge))
		return battery.extended.last_full_charge;
	if (capacity_known(battery.extended.design_capacity))
		return battery.extended.design_capacity;
	return 0;
}


static uint32
battery_percent(const BatteryState& battery)
{
	if (battery.info.capacity == UINT32_MAX)
		return 0;

	uint32 full = battery_full_charge(battery);
	if (full == 0)
		return 0;

	return (uint32)((uint64)battery.info.capacity * 100 / full);
}


// Returns the estimated minutes left while discharging, or -1 when unknown.
static int
battery_minutes_left(const BatteryState& battery)
{
	if ((battery.info.state & BATTERY_DISCHARGING) == 0)
		return -1;

	if (battery.info.capacity == UINT32_MAX
		|| battery.info.current_rate == 0
		|| battery.info.current_rate == UINT32_MAX)
		return -1;

	// Capacity and rate are in the same unit family: mWh and mW, or mAh
	// and mA.
	return (int)(battery.info.capacity * 60.0 / battery.info.current_rate);
}


static void
print_time_left(int minutes)
{
	if (minutes < 0) {
		printf("  -");
		return;
	}

	if (minutes >= 60) {
		printf("  ~%dh%02dm", minutes / 60, minutes % 60);
		return;
	}

	printf("  ~%dm", minutes);
}


static void
print_battery_line(int index, const BatteryState& battery)
{
	if (battery.status != B_OK || !battery_present(battery)) {
		printf("  Battery %d:      not present\n", index);
		return;
	}

	// The driver reports mWh or mAh; print Wh or Ah.
	const char* unit = battery_reports_ma(battery) ? "Ah" : "Wh";

	printf("  Battery %d:      %3" B_PRIu32 "%%  ", index,
		battery_percent(battery));
	if (battery.info.capacity == UINT32_MAX)
		printf("?");
	else
		printf("%.2f", battery.info.capacity / 1000.0);
	printf("/%.2f %s  %s", battery_full_charge(battery) / 1000.0, unit,
		battery_state_name(battery.info.state));

	double rate = battery_rate_mw(battery);
	if (rate >= 0)
		printf("  %.2f W", rate / 1000.0);
	else
		printf("  ? W");

	print_time_left(battery_minutes_left(battery));

	if (battery.hasExtended && battery.extended.design_capacity > 0
		&& battery.extended.design_capacity != UINT32_MAX
		&& battery.extended.last_full_charge > 0
		&& battery.extended.last_full_charge != UINT32_MAX) {
		printf("  health %" B_PRIu32 "%%",
			(uint32)((uint64)battery.extended.last_full_charge * 100
				/ battery.extended.design_capacity));
	}

	if (battery.hasThresholds) {
		printf("  limit %" B_PRIu32 "-%" B_PRIu32 "%%",
			battery.thresholds.start, battery.thresholds.stop);
	}

	printf("\n");
}


static void
print_status()
{
	for (int index = 0; index < sACCount; index++) {
		int online = read_ac(sACFDs[index]);
		const char* text = "unknown";
		if (online == 1)
			text = "online";
		else if (online == 0)
			text = "offline";

		printf("  AC adapter %d:   %s\n", index, text);
	}

	if (sACCount == 0)
		printf("  AC adapter:     not found\n");

	// ACPI often describes more battery slots than the machine has; only
	// list the ones that hold a battery.
	int batteriesShown = 0;
	for (int index = 0; index < sBatteryCount; index++) {
		BatteryState battery;
		read_battery(sBatteryFDs[index], battery);
		if (battery.status != B_OK || !battery_present(battery))
			continue;
		print_battery_line(index, battery);
		batteriesShown++;
	}

	if (sBatteryCount == 0)
		printf("  Battery:        not found\n");
	else if (batteriesShown == 0)
		printf("  Battery:        not present\n");

	for (int index = 0; index < sThermalCount; index++) {
		// keeps the values aligned with two-digit zone numbers
		char label[32];
		snprintf(label, sizeof(label), "Thermal %d:", index);

		float current = 0.0;
		float critical = 0.0;
		if (!read_thermal(sThermalFDs[index], current, critical)) {
			printf("  %-16sunavailable\n", label);
			continue;
		}

		printf("  %-16s%.1f C", label, current);
		if (critical > 0.0f)
			printf(" (critical %.1f C)", critical);
		printf("  [%s]\n", sThermalDrivers[index].String());
	}

	// Idle time over the next second, not since boot.
	cpu_info* before = NULL;
	cpu_info* infos = NULL;
	uint32 count = 0;
	uint32 countAfter = 0;
	bigtime_t beforeTime = 0;
	bigtime_t wallTime = 0;
	intel_energy_sample energyBefore;
	intel_energy_sample energyAfter;
	bool hasEnergyBefore = read_intel_energy(energyBefore);
	if (read_cpus(before, count, beforeTime) == B_OK) {
		snooze(1000000);
		bool hasEnergyAfter = hasEnergyBefore && read_intel_energy(energyAfter);
		if (read_cpus(infos, countAfter, wallTime) == B_OK) {
			if (countAfter < count)
				count = countAfter;

			double average = 0.0;
			printf("  CPU:            %" B_PRIu32 " cores  idle", count);
			for (uint32 index = 0; index < count; index++) {
				double percent = idle_percent(before[index], infos[index],
					beforeTime, wallTime);
				average += percent;
				printf(" %.0f%%", percent);
			}
			if (count > 0)
				average /= count;

			printf("  (avg %.0f%%)  %.0f MHz\n", average,
				average_frequency(infos, count));
			delete[] infos;

			if (hasEnergyAfter) {
				IntelEnergyDelta energy = compute_intel_energy_delta(
					energyBefore, energyAfter, wallTime - beforeTime);
				if (energy.valid) {
					printf("  Intel RAPL:     Pkg %.2f W  Cores %.2f W",
						energy.pkgMw / 1000.0, energy.coresMw / 1000.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PP1) != 0)
						printf("  GPU %.2f W", energy.gpuMw / 1000.0);
					if ((energy.flags & INTEL_ENERGY_HAS_DRAM) != 0)
						printf("  DRAM %.2f W", energy.dramMw / 1000.0);
					printf("\n");

					printf("  Pkg C-states:  ");
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C2) != 0)
						printf(" C2 %.1f%%", energy.pkgC2Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C3) != 0)
						printf(" C3 %.1f%%", energy.pkgC3Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C6) != 0)
						printf(" C6 %.1f%%", energy.pkgC6Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C7) != 0)
						printf(" C7 %.1f%%", energy.pkgC7Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C8) != 0)
						printf(" C8 %.1f%%", energy.pkgC8Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_PKG_C10) != 0)
						printf(" C10 %.1f%%", energy.pkgC10Tenths / 10.0);
					printf("\n");

					printf("  Core C-states: ");
					if ((energy.flags & INTEL_ENERGY_HAS_CORE_C3) != 0)
						printf(" C3 %.1f%%", energy.coreC3Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_CORE_C6) != 0)
						printf(" C6 %.1f%%", energy.coreC6Tenths / 10.0);
					if ((energy.flags & INTEL_ENERGY_HAS_CORE_C7) != 0)
						printf(" C7 %.1f%%", energy.coreC7Tenths / 10.0);
					printf("\n");
				}
			}
		}
		delete[] before;
	}

	int32 mode = get_scheduler_mode();
	const char* modeName = "unknown";
	if (mode == SCHEDULER_MODE_LOW_LATENCY)
		modeName = "low latency";
	else if (mode == SCHEDULER_MODE_POWER_SAVING)
		modeName = "power saving";

	printf("  Scheduler:      %s\n", modeName);
}


static void
print_intel_energy_csv(const IntelEnergyDelta& energyDelta)
{
	if (energyDelta.valid) {
		printf(",%" B_PRIu32 ",%" B_PRIu32 ",",
			energyDelta.pkgMw, energyDelta.coresMw);
		if ((energyDelta.flags & INTEL_ENERGY_HAS_PP1) != 0)
			printf("%" B_PRIu32, energyDelta.gpuMw);
		printf(",");
		if ((energyDelta.flags & INTEL_ENERGY_HAS_DRAM) != 0)
			printf("%" B_PRIu32, energyDelta.dramMw);
		printf(",");
		if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C6) != 0)
			printf("%.1f", energyDelta.pkgC6Tenths / 10.0);
		printf(",");
		if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C7) != 0)
			printf("%.1f", energyDelta.pkgC7Tenths / 10.0);
		printf(",");
		if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C8) != 0)
			printf("%.1f", energyDelta.pkgC8Tenths / 10.0);
		printf(",");
		if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C10) != 0)
			printf("%.1f", energyDelta.pkgC10Tenths / 10.0);
	} else {
		printf(",,,,,,,,");
	}
}


static void
print_monitor(int interval, int count, bool csv)
{
	cpu_info* previous = NULL;
	uint32 cpuCount = 0;
	bigtime_t previousTime = 0;
	if (read_cpus(previous, cpuCount, previousTime) != B_OK) {
		fprintf(stderr, "Cannot read CPU information.\n");
		return;
	}

	intel_energy_sample previousEnergy;
	bool hasPreviousEnergy = read_intel_energy(previousEnergy);
	bigtime_t previousEnergyTime = previousTime;
	bool hasIntelEnergy = sIntelEnergyFD >= 0;

	if (csv) {
		printf("time,ac,battery,percent,rate_mw,thermal_c,idle_percent,"
			"avg_mhz");
		if (hasIntelEnergy) {
			printf(",pkg_mw,cores_mw,gpu_mw,dram_mw,pkg_c6_pct,pkg_c7_pct,"
				"pkg_c8_pct,pkg_c10_pct");
		}
		printf("\n");
		fflush(stdout);
	}

	bigtime_t start = system_time();
	int sample = 0;
	while (!sInterrupted && (count == 0 || sample < count)) {
		snooze((bigtime_t)interval * 1000000);
		if (sInterrupted)
			break;

		cpu_info* current = NULL;
		uint32 currentCount = 0;
		bigtime_t currentTime = 0;
		if (read_cpus(current, currentCount, currentTime) != B_OK)
			break;

		intel_energy_sample currentEnergy;
		IntelEnergyDelta energyDelta;
		memset(&energyDelta, 0, sizeof(energyDelta));
		bool hasCurrentEnergy = hasIntelEnergy
			&& read_intel_energy(currentEnergy);
		if (hasPreviousEnergy && hasCurrentEnergy) {
			energyDelta = compute_intel_energy_delta(previousEnergy,
				currentEnergy, currentTime - previousEnergyTime);
		}
		if (hasCurrentEnergy) {
			previousEnergy = currentEnergy;
			previousEnergyTime = currentTime;
			hasPreviousEnergy = true;
		}

		double idleAverage = 0.0;
		uint32 idleCount = currentCount < cpuCount ? currentCount : cpuCount;
		for (uint32 index = 0; index < idleCount; index++) {
			idleAverage += idle_percent(previous[index], current[index],
				previousTime, currentTime);
		}
		if (idleCount > 0)
			idleAverage /= idleCount;

		int online = sACCount > 0 ? read_ac(sACFDs[0]) : -1;
		float temperature = 0.0;
		float critical = 0.0;
		bool hasTemperature = sThermalCount > 0
			&& read_thermal(sThermalFDs[0], temperature, critical);

		double elapsed = (currentTime - start) / 1000000.0;

		if (csv) {
			bool printed = false;
			for (int index = 0; index < sBatteryCount; index++) {
				BatteryState battery;
				read_battery(sBatteryFDs[index], battery);
				if (!battery_present(battery))
					continue;
				printf("%.1f,%d,%d,%" B_PRIu32 ",", elapsed, online,
					index, battery_percent(battery));
				double rate = battery_rate_mw(battery);
				if (rate >= 0)
					printf("%.0f", rate);
				printf(",");
				if (hasTemperature)
					printf("%.1f", temperature);
				printf(",%.1f,%.0f", idleAverage,
					average_frequency(current, currentCount));
				if (hasIntelEnergy)
					print_intel_energy_csv(energyDelta);
				printf("\n");
				printed = true;
			}
			if (!printed) {
				// No battery nodes, or none holds a battery: still print one
				// row per sample, without the battery columns.
				printf("%.1f,%d,,,,", elapsed, online);
				if (hasTemperature)
					printf("%.1f", temperature);
				printf(",%.1f,%.0f", idleAverage,
					average_frequency(current, currentCount));
				if (hasIntelEnergy)
					print_intel_energy_csv(energyDelta);
				printf("\n");
			}
			fflush(stdout);
		} else {
			printf("[%6.1fs] AC=%s", elapsed,
				online == 1 ? "on" : online == 0 ? "off" : "?");

			for (int index = 0; index < sBatteryCount; index++) {
				BatteryState battery;
				read_battery(sBatteryFDs[index], battery);
				if (!battery_present(battery))
					continue;
				double rate = battery_rate_mw(battery);
				printf("  bat%d=%" B_PRIu32 "%% ", index,
					battery_percent(battery));
				if (rate >= 0)
					printf("%.2fW", rate / 1000.0);
				else
					printf("?W");
				printf(" %s", battery_state_name(battery.info.state));
			}

			if (energyDelta.valid) {
				printf("  pkg=%.2fW", energyDelta.pkgMw / 1000.0);
				if ((energyDelta.flags & INTEL_ENERGY_HAS_PP1) != 0)
					printf(" gpu=%.2fW", energyDelta.gpuMw / 1000.0);
				if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C8) != 0) {
					printf(" pc8=%.0f%%", energyDelta.pkgC8Tenths / 10.0);
					if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C10) != 0)
						printf(" pc10=%.0f%%", energyDelta.pkgC10Tenths / 10.0);
				} else if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C7) != 0) {
					printf(" pc7=%.0f%%", energyDelta.pkgC7Tenths / 10.0);
				} else if ((energyDelta.flags & INTEL_ENERGY_HAS_PKG_C6) != 0) {
					printf(" pc6=%.0f%%", energyDelta.pkgC6Tenths / 10.0);
				}
			}

			if (hasTemperature)
				printf("  %.1fC", temperature);

			printf("  idle=%.0f%%  %.0fMHz\n", idleAverage,
				average_frequency(current, currentCount));
			fflush(stdout);
		}

		delete[] previous;
		previous = current;
		previousTime = currentTime;
		sample++;
	}

	delete[] previous;
}


int
main(int argc, char** argv)
{
	int interval = 2;
	int count = 0;
	bool csv = false;
	bool monitor = false;

	int option;
	static const struct option kLongOptions[] = {
		{ "csv", no_argument, NULL, 'c' },
		{ "interval", required_argument, NULL, 'i' },
		{ "count", required_argument, NULL, 'n' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	while ((option = getopt_long(argc, argv, "chi:n:", kLongOptions, NULL))
			!= -1) {
		switch (option) {
			case 'c':
				csv = true;
				monitor = true;
				break;

			case 'i':
				interval = atoi(optarg);
				monitor = true;
				break;

			case 'n':
				count = atoi(optarg);
				monitor = true;
				break;

			case 'h':
				usage();
				return 0;

			default:
				usage();
				return 1;
		}
	}

	if (interval < 1)
		interval = 1;
	if (count < 0)
		count = 0;

	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);

	open_devices();

	if (monitor)
		print_monitor(interval, count, csv);
	else
		print_status();

	close_devices();
	return 0;
}
