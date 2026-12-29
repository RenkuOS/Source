/*
 * Copyright 2026 Akakor. All rights reserved.
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Read-only access to Intel RAPL energy and Core/Package C-state residency
	counters on supported Intel Atom (Silvermont) and Intel Core processors,
	as described in the Intel 64 and IA-32 Architectures Software Developer's
	Manual, Volume 4.
*/


#include <AutoDeleter.h>
#include <Drivers.h>
#include <KernelExport.h>

#include <stdlib.h>
#include <string.h>

#include <arch_cpu.h>
#include <cpu.h>
#include <kernel.h>
#include <lock.h>
#include <smp.h>
#include <util/AutoLock.h>

#include <unistd.h>

#include "intel_energy.h"
#include "intel_energy_logic.h"


#define ERROR(x...)	dprintf("intel_energy: " x)


#define MSR_FSB_FREQ				0xcd
#define MSR_PKG_C3_RESIDENCY		0x3f8
#define MSR_PKG_C6_RESIDENCY_CORE	0x3f9
#define MSR_PKG_C7_RESIDENCY		0x3fa
#define MSR_PKG_C6_RESIDENCY_SLM	0x3fa
#define MSR_CORE_C3_RESIDENCY		0x3fc
#define MSR_CORE_C6_RESIDENCY		0x3fd
#define MSR_CORE_C7_RESIDENCY		0x3fe
#define MSR_RAPL_POWER_UNIT			0x606
#define MSR_PKG_C2_RESIDENCY		0x60d
#define MSR_PKG_ENERGY_STATUS		0x611
#define MSR_DRAM_ENERGY_STATUS		0x619
#define MSR_PKG_C8_RESIDENCY		0x630
#define MSR_PKG_C10_RESIDENCY		0x632
#define MSR_PP0_ENERGY_STATUS		0x639
#define MSR_PP1_ENERGY_STATUS		0x641


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = {
	"power/intel_energy",
	NULL
};

static const bigtime_t kSampleCacheDuration = 50000;	// 50 ms

static intel_energy_model_info sModelInfo;
static uint32 sSampleFlags;
static uint32 sEnergyUnit;		// nanojoule per step
static uint32 sBusKHz;
static mutex sSampleLock;
static intel_energy_sample* sCachedSample;
static bigtime_t sCachedSampleTime;


static bool
probe_cpu(intel_energy_model_info* out)
{
	// Virtualized CPUs generally do not implement RAPL or C-state MSRs and
	// would #GP on rdmsr.
	if (x86_check_feature(IA32_FEATURE_EXT_HYPERVISOR, FEATURE_EXT))
		return false;

	cpu_ent* cpu = get_cpu_struct();
	if (cpu->arch.vendor != VENDOR_INTEL)
		return false;

	uint8 model = cpu->arch.model + (cpu->arch.extended_model << 4);
	return intel_energy_lookup_model(cpu->arch.family, model, out);
}


static uint32
silvermont_bus_khz()
{
	// MSR_FSB_FREQ bits 2:0, table 2-8 of the SDM, volume 4.
	switch (x86_read_msr(MSR_FSB_FREQ) & 0x7) {
		case 0:
			return 83300;
		case 1:
			return 100000;
		case 2:
			return 133300;
		case 3:
			return 116700;
		case 4:
			return 80000;
	}

	return 0;
}


static uint32
sample_flags_from_caps(uint32 caps)
{
	uint32 flags = 0;
	if ((caps & INTEL_ENERGY_CAP_PP1) != 0)
		flags |= INTEL_ENERGY_HAS_PP1;
	if ((caps & INTEL_ENERGY_CAP_DRAM) != 0)
		flags |= INTEL_ENERGY_HAS_DRAM;
	if ((caps & INTEL_ENERGY_CAP_PKG_C2) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C2;
	if ((caps & INTEL_ENERGY_CAP_PKG_C3) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C3;
	if ((caps & (INTEL_ENERGY_CAP_PKG_C6_3F9 | INTEL_ENERGY_CAP_PKG_C6_3FA)) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C6;
	if ((caps & INTEL_ENERGY_CAP_PKG_C7) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C7;
	if ((caps & INTEL_ENERGY_CAP_PKG_C8) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C8;
	if ((caps & INTEL_ENERGY_CAP_PKG_C10) != 0)
		flags |= INTEL_ENERGY_HAS_PKG_C10;
	if ((caps & INTEL_ENERGY_CAP_CORE_C3) != 0)
		flags |= INTEL_ENERGY_HAS_CORE_C3;
	if ((caps & INTEL_ENERGY_CAP_CORE_C6) != 0)
		flags |= INTEL_ENERGY_HAS_CORE_C6;
	if ((caps & INTEL_ENERGY_CAP_CORE_C7) != 0)
		flags |= INTEL_ENERGY_HAS_CORE_C7;
	return flags;
}


static void
read_core(void* cookie, int cpu)
{
	if (cpu < 0 || cpu >= INTEL_ENERGY_MAX_CPUS)
		return;

	intel_energy_sample* sample = (intel_energy_sample*)cookie;
	const uint32 caps = sModelInfo.flags;

	sample->core_tsc[cpu] = x86_read_msr(IA32_MSR_TSC);
	if ((caps & INTEL_ENERGY_CAP_CORE_C3) != 0)
		sample->core_c3[cpu] = x86_read_msr(MSR_CORE_C3_RESIDENCY);
	if ((caps & INTEL_ENERGY_CAP_CORE_C6) != 0)
		sample->core_c6[cpu] = x86_read_msr(MSR_CORE_C6_RESIDENCY);
	if ((caps & INTEL_ENERGY_CAP_CORE_C7) != 0)
		sample->core_c7[cpu] = x86_read_msr(MSR_CORE_C7_RESIDENCY);

	uint32 ratioMask = sModelInfo.arch == INTEL_ENERGY_ARCH_CORE ? 0xff : 0x7f;
	uint32 ratio = (x86_read_msr(IA32_MSR_PERF_STATUS) >> 8) & ratioMask;
	sample->core_mhz[cpu] = ratio * sBusKHz / 1000;

	if (cpu == 0) {
		sample->package_tsc = sample->core_tsc[0];
		sample->package_energy = (uint32)x86_read_msr(MSR_PKG_ENERGY_STATUS);
		sample->cores_energy = (uint32)x86_read_msr(MSR_PP0_ENERGY_STATUS);

		if ((caps & INTEL_ENERGY_CAP_PP1) != 0)
			sample->gpu_energy = (uint32)x86_read_msr(MSR_PP1_ENERGY_STATUS);
		if ((caps & INTEL_ENERGY_CAP_DRAM) != 0)
			sample->dram_energy = (uint32)x86_read_msr(MSR_DRAM_ENERGY_STATUS);

		if ((caps & INTEL_ENERGY_CAP_PKG_C2) != 0)
			sample->package_c2 = x86_read_msr(MSR_PKG_C2_RESIDENCY);
		if ((caps & INTEL_ENERGY_CAP_PKG_C3) != 0)
			sample->package_c3 = x86_read_msr(MSR_PKG_C3_RESIDENCY);
		if ((caps & INTEL_ENERGY_CAP_PKG_C6_3F9) != 0)
			sample->package_c6 = x86_read_msr(MSR_PKG_C6_RESIDENCY_CORE);
		else if ((caps & INTEL_ENERGY_CAP_PKG_C6_3FA) != 0)
			sample->package_c6 = x86_read_msr(MSR_PKG_C6_RESIDENCY_SLM);
		if ((caps & INTEL_ENERGY_CAP_PKG_C7) != 0)
			sample->package_c7 = x86_read_msr(MSR_PKG_C7_RESIDENCY);
		if ((caps & INTEL_ENERGY_CAP_PKG_C8) != 0)
			sample->package_c8 = x86_read_msr(MSR_PKG_C8_RESIDENCY);
		if ((caps & INTEL_ENERGY_CAP_PKG_C10) != 0)
			sample->package_c10 = x86_read_msr(MSR_PKG_C10_RESIDENCY);
	}
}


//	#pragma mark - device hooks


static status_t
intel_energy_open(const char* name, uint32 flags, void** cookie)
{
	// Restrict raw RAPL energy counters to root to mitigate power
	// side-channel attacks (CVE-2020-8694 / PLATYPUS).
	if (geteuid() != 0)
		return B_PERMISSION_DENIED;

	*cookie = NULL;
	return B_OK;
}


static status_t
intel_energy_close(void* cookie)
{
	return B_OK;
}


static status_t
intel_energy_free(void* cookie)
{
	return B_OK;
}


static status_t
intel_energy_read(void* cookie, off_t position, void* buffer,
	size_t* numBytes)
{
	*numBytes = 0;
	return B_NOT_ALLOWED;
}


static status_t
intel_energy_write(void* cookie, off_t position, const void* buffer,
	size_t* numBytes)
{
	*numBytes = 0;
	return B_NOT_ALLOWED;
}


static status_t
intel_energy_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op != INTEL_ENERGY_GET_SAMPLE)
		return B_DEV_INVALID_IOCTL;

	if (geteuid() != 0)
		return B_PERMISSION_DENIED;

	if (buffer == NULL || length != sizeof(intel_energy_sample))
		return B_BAD_VALUE;

	if (!is_user_address_range(buffer, sizeof(intel_energy_sample)))
		return B_BAD_ADDRESS;

	intel_energy_sample* sample = (intel_energy_sample*)calloc(1,
		sizeof(intel_energy_sample));
	if (sample == NULL)
		return B_NO_MEMORY;
	MemoryDeleter sampleDeleter(sample);

	{
		MutexLocker locker(sSampleLock);
		bigtime_t now = system_time();
		if (sCachedSample != NULL && sCachedSampleTime > 0
			&& now >= sCachedSampleTime
			&& (now - sCachedSampleTime) < kSampleCacheDuration) {
			memcpy(sample, sCachedSample, sizeof(intel_energy_sample));
		} else {
			int32 count = smp_get_num_cpus();
			if (count < 0)
				count = 0;
			else if (count > INTEL_ENERGY_MAX_CPUS)
				count = INTEL_ENERGY_MAX_CPUS;
			sample->cpu_count = (uint32)count;
			sample->energy_unit_nj = sEnergyUnit;
			sample->flags = sSampleFlags;

			call_all_cpus_sync(read_core, sample);

			if (sCachedSample != NULL) {
				memcpy(sCachedSample, sample, sizeof(intel_energy_sample));
				sCachedSampleTime = system_time();
			}
		}
	}

	return user_memcpy(buffer, sample, sizeof(intel_energy_sample));
}


//	#pragma mark - driver hooks


status_t
init_hardware()
{
	intel_energy_model_info info;
	return probe_cpu(&info) ? B_OK : B_ERROR;
}


status_t
init_driver()
{
	if (!probe_cpu(&sModelInfo))
		return B_ERROR;

	uint32 esu = (x86_read_msr(MSR_RAPL_POWER_UNIT) >> 8) & 0x1f;
	if (!intel_energy_unit_nj(sModelInfo.arch, esu, &sEnergyUnit)) {
		ERROR("unexpected energy unit %" B_PRIu32 "\n", esu);
		return B_ERROR;
	}

	sSampleFlags = sample_flags_from_caps(sModelInfo.flags);
	sBusKHz = sModelInfo.arch == INTEL_ENERGY_ARCH_CORE
		? 100000 : silvermont_bus_khz();

	sCachedSample = (intel_energy_sample*)calloc(1,
		sizeof(intel_energy_sample));
	if (sCachedSample == NULL)
		return B_NO_MEMORY;
	sCachedSampleTime = 0;
	mutex_init(&sSampleLock, "intel_energy");

	return B_OK;
}


void
uninit_driver()
{
	mutex_destroy(&sSampleLock);
	free(sCachedSample);
	sCachedSample = NULL;
	sCachedSampleTime = 0;
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	static device_hooks hooks = {
		intel_energy_open,
		intel_energy_close,
		intel_energy_free,
		intel_energy_control,
		intel_energy_read,
		intel_energy_write,
	};

	return &hooks;
}
