/*
 * Copyright 2020-2022, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, <pdziepak@quarnos.org>
 */


#include <cpufreq.h>
#include <driver_settings.h>
#include <KernelExport.h>
#include <stdlib.h>

#include <arch_cpu.h>
#include <cpu.h>
#include <smp.h>
#include <util/AutoLock.h>


#define AMD_PSTATES_MODULE_NAME	CPUFREQ_MODULES_PREFIX "/amd_pstates/v1"


static bool sAvoidBoost = true;

// Optional settings from the "amd_pstates" driver settings file; the
// defaults keep the behaviour of a missing file.
static bool sDisableBoost = false;
static int32 sMaxPerfPercent = 100;
static int32 sEPP = -1;
	// -1: not set, use the scheduler mode's default


static void set_normal_pstate(void* /* dummy */, int cpu);


static void
pstates_set_scheduler_mode(scheduler_mode mode)
{
	sAvoidBoost = mode == SCHEDULER_MODE_POWER_SAVING;
	call_all_cpus(set_normal_pstate, NULL);
}


static status_t
pstates_increase_performance(int delta)
{
	return B_NOT_SUPPORTED;
}


static status_t
pstates_decrease_performance(int delta)
{
	return B_NOT_SUPPORTED;
}


static bool
is_cpu_model_supported(cpu_ent* cpu)
{
	if (cpu->arch.vendor != VENDOR_AMD)
		return false;

	// The CPPC MSRs exist from Zen 2 on; never touch them elsewhere.
	if (cpu->arch.family + cpu->arch.extended_family < 0x17)
		return false;

	return (cpu->arch.feature[FEATURE_EXT_8_EBX] & IA32_FEATURE_CPPC) != 0;
}


static bool
has_core_performance_boost(int cpu)
{
	return (gCPU[cpu].arch.feature[FEATURE_EXT_7_EDX] & IA32_FEATURE_CPB) != 0;
}


/*!	Parses an integer setting into \a _value if it is in [min, max].
	A missing key leaves \a _value unchanged, an invalid one is logged and
	ignored.
*/
static void
get_integer_setting(void* handle, const char* key, int32 min, int32 max,
	int32* _value)
{
	const char* string = get_driver_parameter(handle, key, NULL, NULL);
	if (string == NULL)
		return;

	char* end;
	long value = strtol(string, &end, 0);
	if (end == string || *end != '\0' || value < min || value > max) {
		dprintf("amd_pstates: ignoring invalid %s \"%s\"\n", key, string);
		return;
	}
	*_value = value;
}


static void
load_settings()
{
	void* handle = load_driver_settings("amd_pstates");
	if (handle == NULL)
		return;

	sDisableBoost = !get_driver_boolean_parameter(handle, "boost", true, true);
	get_integer_setting(handle, "max_perf_percent", 1, 100, &sMaxPerfPercent);
	get_integer_setting(handle, "epp", 0, 255, &sEPP);

	unload_driver_settings(handle);
}


static void
set_normal_pstate(void* /* dummy */, int cpu)
{
	x86_write_msr(MSR_AMD_CPPC_ENABLE, 1);

	// This runs on all CPUs at once, and the capabilities differ per core
	// (highest perf is a preferred-core ranking), so keep them local.
	uint64 cap1 = x86_read_msr(MSR_AMD_CPPC_CAP1);
	uint32 lowest = AMD_CPPC_LOWEST_PERF(cap1);
	uint32 efficient = AMD_CPPC_LOWNONLIN_PERF(cap1);
	uint32 guaranteed = AMD_CPPC_NOMINAL_PERF(cap1);
	uint32 highest = AMD_CPPC_HIGHEST_PERF(cap1);

	if (sDisableBoost && has_core_performance_boost(cpu)) {
		// Core Performance Boost off; change only the CpbDis bit
		uint64 hwcr = x86_read_msr(MSR_F10H_HWCR);
		if ((hwcr & HWCR_CPBDIS) == 0)
			x86_write_msr(MSR_F10H_HWCR, hwcr | HWCR_CPBDIS);
	}

	// The settings only ever lower the limit and raise EPP (towards power
	// saving) relative to the scheduler mode's default; the more restrictive
	// of the mode and the settings wins.
	uint32 maxPerf = sAvoidBoost || sDisableBoost ? guaranteed : highest;
	if (sMaxPerfPercent < 100) {
		uint32 cap = lowest + (highest - lowest) * sMaxPerfPercent / 100;
		maxPerf = min_c(maxPerf, max_c(cap, efficient));
	}

	uint32 epp = sAvoidBoost
		? AMD_CPPC_EPP_BALANCE_PERFORMANCE : AMD_CPPC_EPP_PERFORMANCE;
	if (sEPP >= 0)
		epp = sAvoidBoost ? max_c(epp, (uint32)sEPP) : sEPP;

	uint64 request = AMD_CPPC_MIN_PERF(efficient);
	request |= AMD_CPPC_MAX_PERF(maxPerf);
	request |= AMD_CPPC_EPP_PERF(epp);
	x86_write_msr(MSR_AMD_CPPC_REQ, request & 0xffffffff);
}


static status_t
init_pstates()
{
	if (!x86_check_feature(IA32_FEATURE_CPPC, FEATURE_EXT_8_EBX))
		return B_ERROR;

	int32 cpuCount = smp_get_num_cpus();
	for (int32 i = 0; i < cpuCount; i++) {
		if (!is_cpu_model_supported(&gCPU[i]))
			return B_ERROR;
	}

	dprintf("using AMD P-States (capabilities: 0x%08" B_PRIx64 ")\n",
		x86_read_msr(MSR_AMD_CPPC_CAP1));

	load_settings();

	pstates_set_scheduler_mode(SCHEDULER_MODE_LOW_LATENCY);

	call_all_cpus_sync(set_normal_pstate, NULL);

	// Report what this CPU now runs with (other cores differ only in their
	// own highest perf).
	cpu_status state = disable_interrupts();
	int cpu = smp_get_current_cpu();
	uint64 request = x86_read_msr(MSR_AMD_CPPC_REQ);
	uint64 cap1 = x86_read_msr(MSR_AMD_CPPC_CAP1);
	const char* boost = "on";
	if (!has_core_performance_boost(cpu))
		boost = "not supported";
	else if ((x86_read_msr(MSR_F10H_HWCR) & HWCR_CPBDIS) != 0)
		boost = "off";
	restore_interrupts(state);

	dprintf("amd_pstates: boost %s, epp 0x%02" B_PRIx64 ", max perf %" B_PRIu64
		"/%" B_PRIu64 " (nominal %" B_PRIu64 ", min %" B_PRIu64 ") on cpu %d\n",
		boost, (request >> 24) & 0xff, request & 0xff,
		AMD_CPPC_HIGHEST_PERF(cap1), AMD_CPPC_NOMINAL_PERF(cap1),
		(request >> 8) & 0xff, cpu);
	return B_OK;
}


static status_t
uninit_pstates()
{
	call_all_cpus_sync(set_normal_pstate, NULL);

	return B_OK;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_pstates();

		case B_MODULE_UNINIT:
			uninit_pstates();
			return B_OK;
	}

	return B_ERROR;
}


static cpufreq_module_info sAMDPStates = {
	{
		AMD_PSTATES_MODULE_NAME,
		0,
		std_ops,
	},

	1.0f,

	pstates_set_scheduler_mode,

	pstates_increase_performance,
	pstates_decrease_performance,
};


module_info* modules[] = {
	(module_info*)&sAMDPStates,
	NULL
};

