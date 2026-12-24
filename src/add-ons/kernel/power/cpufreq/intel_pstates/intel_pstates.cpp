/*
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, <pdziepak@quarnos.org>
 */


#include <cpufreq.h>
#include <KernelExport.h>
#include <new>

#include <arch_cpu.h>
#include <arch/x86/arch_acpi_processor.h>
#include <cpu.h>
#include <smp.h>
#include <util/AutoLock.h>


#define INTEL_PSTATES_MODULE_NAME	CPUFREQ_MODULES_PREFIX "/intel_pstates/v1"

#define IA32_MSR_MISC_PWR_MGMT		0x1aa
#define MISC_PWR_MGMT_EIST_HW_COORDINATION_DISABLE	(1 << 0)


// How often a CPU may re-evaluate its P-state.
const int kMinimalInterval = 50000;

// With software coordination, how often a CPU may re-evaluate its P-state,
// and so the shortest window its busy time is measured over.
const bigtime_t kSampleInterval = 10000;

// With software coordination, how long the target of a CPU that has not
// sampled itself again (because it is idle) still counts for its package.
const bigtime_t kTargetLifetime = 50000;

static uint16 sMinPState;
static uint16 sMaxPState;
static uint16 sBoostPState;
static bool sHWPActive;
static bool sHWPEPP;
static uint8 sHWPLowest;
static uint8 sHWPGuaranteed;
static uint8 sHWPEfficient;
static uint8 sHWPHighest;
static bool sHWPPackage;
static uint8 sPerfCtlShift;

static bool sAvoidBoost;

// The firmware can turn off the hardware coordination of the P-state
// requests of the cores of a package. The package then runs at the request
// written last, by any of them, and the requests have to be coordinated in
// software, as the ACPI _PSD SW_ALL coordination type demands.
static bool sSoftwareCoordination;


struct CPUEntry {
				CPUEntry();

	uint16		fCurrentPState;

	bigtime_t	fLastUpdate;
	bigtime_t	fLastSample;

	uint64		fPrevAperf;
	uint64		fPrevMperf;
	uint64		fPrevTsc;

	// software coordination only
	int32		fPackage;
	uint16		fTarget;
	bigtime_t	fTargetTime;
} CACHE_LINE_ALIGN;
static CPUEntry* sCPUEntries;

struct PackageEntry {
	spinlock	fLock;
	uint16		fRequest;
} CACHE_LINE_ALIGN;
static PackageEntry* sPackageEntries;


CPUEntry::CPUEntry()
	:
	fCurrentPState(sMinPState - 1),
	fLastUpdate(0),
	fLastSample(0),
	fPrevAperf(0),
	fPrevMperf(0),
	fPrevTsc(0),
	fPackage(0),
	fTarget(0),
	fTargetTime(0)
{
}


static void set_normal_pstate(void* /* dummy */, int cpu);


static void
pstates_set_scheduler_mode(scheduler_mode mode)
{
	sAvoidBoost = mode == SCHEDULER_MODE_POWER_SAVING;
	if (sHWPActive)
		call_all_cpus(set_normal_pstate, NULL);
}


static int
measure_pstate(CPUEntry* entry)
{
	InterruptsLocker locker;

	uint64 mperf = x86_read_msr(IA32_MSR_MPERF);
	uint64 aperf = x86_read_msr(IA32_MSR_APERF);

	locker.Unlock();

	if (mperf == 0 || mperf == entry->fPrevMperf)
		return sMinPState;

	// Round to the nearest P-state, the ratio is often slightly too low.
	uint64 mperfDelta = mperf - entry->fPrevMperf;
	int oldPState = (sMaxPState * (aperf - entry->fPrevAperf) + mperfDelta / 2)
		/ mperfDelta;
	oldPState = min_c(max_c(oldPState, sMinPState), sBoostPState);
	entry->fPrevAperf = aperf;
	entry->fPrevMperf = mperf;

	return oldPState;
}


/*!	Samples APERF, MPERF and the TSC of the current CPU. Returns the share of
	the time since the previous sample the CPU was not idle (MPERF only counts
	in C0, at the TSC rate), scaled to kCPUPerformanceScaleMax, and the
	average P-state it ran at while it was not idle. Returns false if there is
	no previous sample to compare with.
*/
static bool
sample_cpu(CPUEntry* entry, int& _busy, int& _averagePState)
{
	InterruptsLocker locker;

	uint64 mperf = x86_read_msr(IA32_MSR_MPERF);
	uint64 aperf = x86_read_msr(IA32_MSR_APERF);
	uint64 tsc = __builtin_ia32_rdtsc();

	locker.Unlock();

	uint64 mperfDelta = mperf - entry->fPrevMperf;
	uint64 aperfDelta = aperf - entry->fPrevAperf;
	uint64 tscDelta = tsc - entry->fPrevTsc;
	bool valid = entry->fPrevTsc != 0 && tscDelta != 0 && mperfDelta != 0;

	entry->fPrevAperf = aperf;
	entry->fPrevMperf = mperf;
	entry->fPrevTsc = tsc;
	entry->fLastSample = system_time();

	if (!valid)
		return false;

	_busy = min_c(mperfDelta * kCPUPerformanceScaleMax / tscDelta,
		(uint64)kCPUPerformanceScaleMax);
	_averagePState = sMaxPState * aperfDelta / mperfDelta;
	return true;
}


static inline void
set_pstate(uint16 pstate)
{
	CPUEntry* entry = &sCPUEntries[smp_get_current_cpu()];
	pstate = min_c(max_c(sMinPState, pstate), sBoostPState);

	if (entry->fCurrentPState != pstate) {
		entry->fLastUpdate = system_time();
		entry->fCurrentPState = pstate;

		x86_write_msr(IA32_MSR_PERF_CTL, (uint64)pstate << sPerfCtlShift);
	}
}


/*!	Asks for the highest P-state any CPU of the package of the current one
	wants, \a target for the current CPU, so that the package runs at it
	whichever CPU writes its request last.
*/
static void
set_package_pstate(uint16 target)
{
	// Disable interrupts before looking up the current CPU, so that the
	// thread cannot migrate between the lookup and the PERF_CTL write.
	InterruptsLocker interruptsLocker;

	int32 cpu = smp_get_current_cpu();
	CPUEntry* entry = &sCPUEntries[cpu];
	PackageEntry* package = &sPackageEntries[entry->fPackage];
	bigtime_t now = system_time();

	SpinLocker locker(package->fLock);

	entry->fTarget = target;
	entry->fTargetTime = now;

	uint16 request = target;
	int32 cpuCount = smp_get_num_cpus();
	for (int32 i = 0; i < cpuCount; i++) {
		CPUEntry* other = &sCPUEntries[i];
		if (i == cpu || other->fPackage != entry->fPackage
			|| now - other->fTargetTime >= kTargetLifetime) {
			continue;
		}
		request = max_c(request, other->fTarget);
	}

	if (package->fRequest != request) {
		package->fRequest = request;
		entry->fCurrentPState = request;
		x86_write_msr(IA32_MSR_PERF_CTL, (uint64)request << sPerfCtlShift);
	}
}


/*!	With software coordination, picks the P-state for the current CPU from
	how busy it has been, the way Linux' intel_pstate does without HWP.

	A relative target would not work here: all cores of the package run at
	the request written last, so the clock a CPU measures is whatever the
	package happens to run at, and a target derived from it stays low even
	when the CPU is fully busy. The target is an absolute one instead, with
	25% headroom, so a busy CPU asks for the highest P-state at its next
	sample. And an idle CPU keeps asking for the same, lowest, P-state
	instead of a different one every time it wakes up.
*/
static void
update_pstate()
{
	// Disable interrupts before looking up the current CPU, so that the
	// thread cannot migrate away from the entry it samples into.
	InterruptsLocker locker;

	CPUEntry* entry = &sCPUEntries[smp_get_current_cpu()];

	if (system_time() - entry->fLastSample < kSampleInterval)
		return;

	int busy;
	int averagePState;
	if (!sample_cpu(entry, busy, averagePState))
		return;

	int target = sBoostPState + sBoostPState / 4;
	target = target * busy / kCPUPerformanceScaleMax;

	// Damp the drop when the CPU ran faster than the target during the last
	// period, so that a workload moving between CPUs doesn't lose speed.
	if (averagePState > target)
		target += (averagePState - target) / 2;

	// When saving power, only boost a CPU that is close to fully busy.
	if (sAvoidBoost && target < (sMaxPState + sBoostPState) / 2)
		target = min_c(target, sMaxPState);

	target = min_c(max_c(target, sMinPState), sBoostPState);
	set_package_pstate(target);
}


/*!	Returns how many of the \a range P-states to move for \a delta.
	This is rounded up: with only a few P-states, the last ones before the
	limit would otherwise never be reached.
*/
static inline int
pstate_step(int range, int delta)
{
	return (range * delta + kCPUPerformanceScaleMax - 1)
		/ kCPUPerformanceScaleMax;
}


static status_t
pstates_increase_performance(int delta)
{
	if (sHWPActive)
		return B_NOT_SUPPORTED;

	if (sSoftwareCoordination) {
		update_pstate();
		return B_OK;
	}

	CPUEntry* entry = &sCPUEntries[smp_get_current_cpu()];

	if (system_time() - entry->fLastUpdate < kMinimalInterval)
		return B_OK;

	int pState = measure_pstate(entry);
	pState += pstate_step(sBoostPState - pState, delta);

	if (sAvoidBoost && pState < (sMaxPState + sBoostPState) / 2)
		pState = min_c(pState, sMaxPState);

	set_pstate(pState);
	return B_OK;
}


static status_t
pstates_decrease_performance(int delta)
{
	if (sHWPActive)
		return B_NOT_SUPPORTED;

	if (sSoftwareCoordination) {
		if (delta >= kCPUPerformanceScaleMax) {
			// The scheduler asks for the lowest P-state outright, e.g. for
			// a CPU being disabled. It repeats that on every wakeup of the
			// idle thread, so once the target is the minimum, stay out of
			// the package lock.
			InterruptsLocker locker;
			if (sCPUEntries[smp_get_current_cpu()].fTarget != sMinPState)
				set_package_pstate(sMinPState);
		} else
			update_pstate();
		return B_OK;
	}

	CPUEntry* entry = &sCPUEntries[smp_get_current_cpu()];

	if (system_time() - entry->fLastUpdate < kMinimalInterval)
		return B_OK;

	int pState = measure_pstate(entry);
	pState -= pstate_step(pState - sMinPState, delta);

	set_pstate(pState);
	return B_OK;
}


static bool
is_cpu_model_supported(cpu_ent* cpu, bool& _ratioInLowByte)
{
	uint8 model = cpu->arch.model + (cpu->arch.extended_model << 4);

	_ratioInLowByte = false;

	if (cpu->arch.vendor != VENDOR_INTEL)
		return false;

	if (cpu->arch.family != 6)
		return false;

	if (x86_check_feature(IA32_FEATURE_HWP, FEATURE_6_EAX))
		return true;

	// Before Sandy Bridge, the target ratio is written to the low byte of
	// IA32_PERF_CTL instead of bits 15:8 (the ACPI _PSS control values
	// on these machines are the plain ratio).
	const uint8 kRatioInLowByteFamily6Models[] = {
		0x25	// Westmere: Arrandale, Clarkdale
	};
	for (size_t i = 0; i < B_COUNT_OF(kRatioInLowByteFamily6Models); i++) {
		if (model == kRatioInLowByteFamily6Models[i]) {
			_ratioInLowByte = true;
			return true;
		}
	}

	const uint8 kSupportedFamily6Models[] = {
		0x2a, 0x2d, 0x3a, 0x3c, 0x3d, 0x3e, 0x3f, 0x45, 0x46, 0x47, 0x4a,
		0x4d, 0x4e, 0x4f, 0x55, 0x56, 0x57, 0x5a, 0x5c, 0x5e, 0x5f, 0x75,
		0x7a, 0x85
	};
	/* TODO: support Atom Silvermont and Airmont: 0x37, 0x4c */
	const int kSupportedFamily6ModelsCount
		= sizeof(kSupportedFamily6Models) / sizeof(uint8);

	int i;
	for (i = 0; i < kSupportedFamily6ModelsCount; i++) {
		if (model == kSupportedFamily6Models[i])
			break;
	}

	return i != kSupportedFamily6ModelsCount;
}


static void
set_normal_pstate(void* /* dummy */, int cpu)
{
	if (sHWPActive) {
		if (x86_check_feature(IA32_FEATURE_HWP_NOTIFY, FEATURE_6_EAX))
			x86_write_msr(IA32_MSR_HWP_INTERRUPT, 0);
		x86_write_msr(IA32_MSR_PM_ENABLE, 1);
		uint64 hwpRequest = x86_read_msr(IA32_MSR_HWP_REQUEST);
		uint64 caps = x86_read_msr(IA32_MSR_HWP_CAPABILITIES);
		sHWPLowest = IA32_HWP_CAPS_LOWEST_PERFORMANCE(caps);
		sHWPEfficient = IA32_HWP_CAPS_EFFICIENT_PERFORMANCE(caps);
		sHWPGuaranteed = IA32_HWP_CAPS_GUARANTEED_PERFORMANCE(caps);
		sHWPHighest = IA32_HWP_CAPS_HIGHEST_PERFORMANCE(caps);

		hwpRequest &= ~IA32_HWP_REQUEST_DESIRED_PERFORMANCE;
		hwpRequest &= ~IA32_HWP_REQUEST_ACTIVITY_WINDOW;

		hwpRequest &= ~IA32_HWP_REQUEST_MINIMUM_PERFORMANCE;
		hwpRequest |= sHWPLowest;

		hwpRequest &= ~IA32_HWP_REQUEST_MAXIMUM_PERFORMANCE;
		hwpRequest |= sHWPHighest << 8;

		if (x86_check_feature(IA32_FEATURE_HWP_EPP, FEATURE_6_EAX)) {
			hwpRequest &= ~IA32_HWP_REQUEST_ENERGY_PERFORMANCE_PREFERENCE;
			hwpRequest |= (sAvoidBoost ? 0x80ULL : 0x0ULL) << 24;
		} else if (x86_check_feature(IA32_FEATURE_EPB, FEATURE_6_ECX)) {
			uint64 perfBias = x86_read_msr(IA32_MSR_ENERGY_PERF_BIAS);
			perfBias &= ~(0xfULL << 0);
			perfBias |= (sAvoidBoost ? 0xfULL : 0x0ULL) << 0;
			x86_write_msr(IA32_MSR_ENERGY_PERF_BIAS, perfBias);
		}

		if (sHWPPackage) {
			x86_write_msr(IA32_MSR_HWP_REQUEST, hwpRequest
				| IA32_HWP_REQUEST_PACKAGE_CONTROL);
			x86_write_msr(IA32_MSR_HWP_REQUEST_PKG, hwpRequest);
		} else
			x86_write_msr(IA32_MSR_HWP_REQUEST, hwpRequest);
	} else {
		if (sSoftwareCoordination) {
			int busy;
			int averagePState;
			sample_cpu(&sCPUEntries[cpu], busy, averagePState);

			// With the shared package request, fCurrentPState does not
			// reliably mirror IA32_MSR_PERF_CTL, so write it unconditionally
			// and bring the package bookkeeping along.
			CPUEntry* entry = &sCPUEntries[cpu];
			PackageEntry* package = &sPackageEntries[entry->fPackage];

			InterruptsSpinLocker locker(package->fLock);

			entry->fCurrentPState = sMaxPState;
			entry->fTarget = sMaxPState;
			entry->fTargetTime = system_time();
			package->fRequest = sMaxPState;

			x86_write_msr(IA32_MSR_PERF_CTL,
				(uint64)sMaxPState << sPerfCtlShift);
		} else {
			measure_pstate(&sCPUEntries[cpu]);
			set_pstate(sMaxPState);
		}
	}
}


static status_t
init_pstates()
{
	if (!x86_check_feature(IA32_FEATURE_MSR, FEATURE_COMMON))
		return B_ERROR;

	if (!x86_check_feature(IA32_FEATURE_APERFMPERF, FEATURE_6_ECX))
		return B_ERROR;

	bool ratioInLowByte = false;
	int32 cpuCount = smp_get_num_cpus();
	for (int32 i = 0; i < cpuCount; i++) {
		if (!is_cpu_model_supported(&gCPU[i], ratioInLowByte))
			return B_ERROR;
	}

	if (ratioInLowByte) {
		// Without Enhanced SpeedStep, IA32_PERF_CTL is not usable.
		if (!x86_check_feature(IA32_FEATURE_EXT_EST, FEATURE_EXT))
			return B_ERROR;
		sPerfCtlShift = 0;
	} else
		sPerfCtlShift = 8;

	uint64 platformInfo = x86_read_msr(IA32_MSR_PLATFORM_INFO);
	sHWPEPP = x86_check_feature(IA32_FEATURE_HWP_EPP, FEATURE_6_EAX);
	sHWPActive = (x86_check_feature(IA32_FEATURE_HWP, FEATURE_6_EAX)
		&& sHWPEPP);
	if (sHWPActive && (x86_read_msr(IA32_MSR_PM_ENABLE) & 1) == 0) {
		// Firmware that left HWP off may keep handling the HWP
		// notifications in SMM, and hang once HWP is on, unless the OS told
		// it through _OSC or _PDC that it handles them itself (Linux
		// arch_acpi_set_proc_cap_bits(), FreeBSD PR 253288).
		// Firmware without _OSC or _PDC on any processor has no such
		// handover, so HWP stays possible there, as on Linux.
		// With ACPI off nothing can be told, so HWP stays off then on
		// purpose: slower, but it cannot freeze.
		int32 result = x86_acpi_processor_result(NULL);
		if (result != X86_ACPI_PROCESSOR_OSC
			&& result != X86_ACPI_PROCESSOR_PDC
			&& result != X86_ACPI_PROCESSOR_NO_METHODS) {
			dprintf("intel_pstates: HWP not enabled, the firmware was not "
				"told through _OSC or _PDC\n");
			sHWPActive = false;
		}
	}
	sMinPState = (platformInfo >> 40) & 0xff;
	sMaxPState = (platformInfo >> 8) & 0xff;
	if (ratioInLowByte) {
		// TODO: Turbo Boost is requested differently on these processors and
		// is not supported yet; stay within the non-turbo range.
		sBoostPState = sMaxPState;
	} else {
		sBoostPState = max_c(x86_read_msr(IA32_MSR_TURBO_RATIO_LIMIT) & 0xff,
			sMaxPState);
	}
	/* x86_check_feature(IA32_FEATURE_HWP_PLR, FEATURE_6_EAX)) */
	sHWPPackage = false;

	// IA32_MSR_MISC_PWR_MGMT exists since Nehalem. Every model accepted by
	// is_cpu_model_supported() is Nehalem or later (Westmere, Sandy Bridge
	// and up, or HWP-capable), so the unguarded RDMSR cannot fault here.
	sSoftwareCoordination = !sHWPActive && cpuCount > 1
		&& (x86_read_msr(IA32_MSR_MISC_PWR_MGMT)
			& MISC_PWR_MGMT_EIST_HW_COORDINATION_DISABLE) != 0;

	dprintf("using Intel P-States: min %" B_PRIu16 ", max %" B_PRIu16
		", boost %" B_PRIu16 "%s%s\n", sMinPState, sMaxPState, sBoostPState,
		sHWPActive ? ", HWP active" : "",
		sSoftwareCoordination ? ", software coordination" : "");

	if (sMaxPState <= sMinPState || sMaxPState == 0) {
		dprintf("unexpected or invalid Intel P-States limits, aborting\n");
		return B_ERROR;
	}

	sCPUEntries = new(std::nothrow) CPUEntry[cpuCount];
	if (sCPUEntries == NULL)
		return B_NO_MEMORY;

	if (sSoftwareCoordination) {
		sPackageEntries = new(std::nothrow) PackageEntry[cpuCount];
		if (sPackageEntries == NULL) {
			delete[] sCPUEntries;
			sCPUEntries = NULL;
			return B_NO_MEMORY;
		}

		// A package is indexed by its first CPU.
		for (int32 i = 0; i < cpuCount; i++) {
			B_INITIALIZE_SPINLOCK(&sPackageEntries[i].fLock);
			sPackageEntries[i].fRequest = 0;

			int32 package = i;
			for (int32 j = 0; j < i; j++) {
				if (gCPU[j].topology_id[CPU_TOPOLOGY_PACKAGE]
						== gCPU[i].topology_id[CPU_TOPOLOGY_PACKAGE]) {
					package = j;
					break;
				}
			}
			sCPUEntries[i].fPackage = package;
		}
	}

	pstates_set_scheduler_mode(SCHEDULER_MODE_LOW_LATENCY);

	call_all_cpus_sync(set_normal_pstate, NULL);
	return B_OK;
}


static status_t
uninit_pstates()
{
	call_all_cpus_sync(set_normal_pstate, NULL);
	delete[] sCPUEntries;
	sCPUEntries = NULL;
	delete[] sPackageEntries;
	sPackageEntries = NULL;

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


static cpufreq_module_info sIntelPStates = {
	{
		INTEL_PSTATES_MODULE_NAME,
		0,
		std_ops,
	},

	1.0f,

	pstates_set_scheduler_mode,

	pstates_increase_performance,
	pstates_decrease_performance,
};


module_info* modules[] = {
	(module_info*)&sIntelPStates,
	NULL
};

