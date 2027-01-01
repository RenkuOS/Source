/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	CPU frequency scaling for the Amlogic S905X.

	The four cores share one clock and one supply. Both belong to the system
	control processor (the meson_scpi module): its firmware has the table of
	operating points for the board, and changes clock and voltage together.
	This module only chooses a point; no voltage or PLL value comes from here.
	The firmware can run slower than the point says: on a Beelink Mini MXIII II
	the cycle counter measures 1416 MHz at the point of 2016 MHz, and 1248 MHz
	at that of 1416 MHz.

	The clock follows the load of the busiest CPU: above HIGH_LOAD to the
	highest point at once, below LOW_LOAD one point down. Power saving mode
	goes down to the lowest point, low latency mode (the default) to the
	highest point that is no more than half the highest clock, so that a sudden
	load does not start too slowly.

	Both modes are limited by the temperature, with the limits of Linux
	(meson-gx.dtsi): from WARM the limit goes one point down every
	THERMAL_INTERVAL until the temperature falls, from HOT it is the lowest
	point at once, and below COOL it goes up again. Without a temperature, the
	CPUs run no faster than the boot loader had them.

	There is no cpuidle module next to this one. An idle CPU waits in WFI,
	and Amlogic's device tree has no deeper idle states either.
*/


#include <string.h>

#include <KernelExport.h>

#include <cpu.h>
#include <cpufreq.h>
#include <meson_scpi.h>
#include <smp.h>


#define MESON_CPUFREQ_MODULE_NAME	CPUFREQ_MODULES_PREFIX "/meson_cpufreq/v1"

#define INFO(x...)	dprintf("meson_cpufreq: " x)
#define ERROR(x...)	dprintf("meson_cpufreq: " x)

#define LOAD_INTERVAL		100000
#define HIGH_LOAD			80			// percent
#define LOW_LOAD			40

#define THERMAL_INTERVAL	1000000
#define HOT					90			// degrees Celsius
#define WARM				80
#define COOL				78


static meson_scpi_module_info* sSCPI;

static meson_scpi_point sPoints[MESON_SCPI_MAX_POINTS];
static int32 sHighest;
static int32 sLowLatencyFloor;
static int32 sBootPoint;

static thread_id sThread = -1;
static volatile bool sQuit;
static volatile bool sPowerSaving;


static inline uint32
megahertz(int32 point)
{
	return sPoints[point].hertz / 1000000;
}


/*!	The load of the busiest CPU since the last call, in percent. */
static int32
busiest_load(bigtime_t* lastActive, bigtime_t& lastTime)
{
	bigtime_t now = system_time();
	bigtime_t busiest = 0;
	for (int32 i = 0; i < smp_get_num_cpus(); i++) {
		bigtime_t active = cpu_get_active_time(i);
		busiest = max_c(busiest, active - lastActive[i]);
		lastActive[i] = active;
	}
	int32 load = busiest * 100 / max_c(now - lastTime, 1);
	lastTime = now;
	return load;
}


/*!	The highest point that the temperature allows, after \a limit.
	\a lastCelsius is the temperature of the last call.
*/
static int32
thermal_limit(int32 limit, int32& lastCelsius)
{
	int32 celsius;
	if (sSCPI->get_temperature(&celsius) != B_OK)
		return min_c(limit, sBootPoint);

	int32 newLimit = limit;
	if (celsius >= HOT)
		newLimit = 0;
	else if (celsius >= WARM && celsius >= lastCelsius)
		newLimit = max_c(limit - 1, 0);
	else if (celsius < COOL)
		newLimit = min_c(limit + 1, sHighest);
	lastCelsius = celsius;

	if ((newLimit == sHighest) != (limit == sHighest)) {
		INFO("%" B_PRId32 " C: %s\n", celsius, newLimit == sHighest
			? "back to full speed" : "slowing down");
	}
	return newLimit;
}


static status_t
cpufreq_thread(void*)
{
	bigtime_t lastActive[SMP_MAX_CPUS] = {};
	bigtime_t lastTime = 0;
	bigtime_t nextThermalCheck = 0;
	int32 limit = sHighest;
	int32 lastCelsius = 0;
	int32 current = sBootPoint;
	int32 wanted = sHighest;
	bool failed = false;

	while (!sQuit) {
		int32 load = busiest_load(lastActive, lastTime);
		if (load > HIGH_LOAD)
			wanted = sHighest;
		else if (load < LOW_LOAD)
			wanted--;
		wanted = max_c(wanted, sPowerSaving ? 0 : sLowLatencyFloor);

		if (system_time() >= nextThermalCheck) {
			limit = thermal_limit(limit, lastCelsius);
			nextThermalCheck = system_time() + THERMAL_INTERVAL;
		}
		wanted = min_c(wanted, limit);

		if (wanted != current) {
			status_t status = sSCPI->set_point(wanted);
			// After a timeout the firmware may still set the point: send the next
			// one in any case.
			current = status == B_OK ? wanted : -1;
			if (status != B_OK && !failed) {
				ERROR("could not set %" B_PRIu32 " MHz: %s\n",
					megahertz(wanted), strerror(status));
			}
			failed = status != B_OK;
		}
		snooze(LOAD_INTERVAL);
	}
	return B_OK;
}


// #pragma mark - module


static void
set_scheduler_mode(scheduler_mode mode)
{
	sPowerSaving = mode == SCHEDULER_MODE_POWER_SAVING;
}


static status_t
change_performance(int delta)
{
	// The scheduler asks with its locks held, for one CPU at a time. The clock
	// is shared and slow to change: the thread looks at all CPUs instead.
	return B_NOT_SUPPORTED;
}


static status_t
init()
{
	status_t status = get_module(MESON_SCPI_MODULE_NAME,
		(module_info**)&sSCPI);
	if (status != B_OK)
		return status;

	uint32 count;
	uint32 bootPoint;
	status = sSCPI->get_points(sPoints, &count);
	if (status == B_OK)
		status = sSCPI->get_point(&bootPoint);
	if (status == B_OK && bootPoint >= count)
		status = B_BAD_DATA;
	if (status != B_OK) {
		ERROR("no operating points: %s\n", strerror(status));
		put_module(MESON_SCPI_MODULE_NAME);
		return status;
	}

	for (uint32 i = 0; i < count; i++) {
		INFO("%" B_PRIu32 " MHz, %" B_PRIu32 " mV%s\n", megahertz(i),
			sPoints[i].millivolts, i == bootPoint ? " (now)" : "");
	}

	sHighest = count - 1;
	sBootPoint = bootPoint;
	sLowLatencyFloor = 0;
	while (sLowLatencyFloor < sHighest && sPoints[sLowLatencyFloor + 1].hertz
			<= sPoints[sHighest].hertz / 2) {
		sLowLatencyFloor++;
	}

	// above the threads that make the load: they must not keep it from
	// slowing the CPUs down
	sQuit = false;
	sThread = spawn_kernel_thread(cpufreq_thread, "meson cpufreq",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (sThread < 0) {
		put_module(MESON_SCPI_MODULE_NAME);
		return sThread;
	}
	resume_thread(sThread);
	return B_OK;
}


static void
uninit()
{
	sQuit = true;
	wait_for_thread(sThread, NULL);
	put_module(MESON_SCPI_MODULE_NAME);
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init();
		case B_MODULE_UNINIT:
			uninit();
			return B_OK;
	}
	return B_ERROR;
}


static cpufreq_module_info sModule = {
	{
		MESON_CPUFREQ_MODULE_NAME,
		0,
		std_ops,
	},

	1.0f,

	set_scheduler_mode,
	change_performance,
	change_performance,
};


module_info* modules[] = {
	(module_info*)&sModule,
	NULL
};
