/*
 * Copyright 2026 Akakor. All rights reserved.
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _INTEL_ENERGY_H
#define _INTEL_ENERGY_H


#include <Drivers.h>


/*!	Interface of the intel_energy driver, which publishes
	/dev/power/intel_energy. It reports Intel RAPL energy and Core/Package
	C-state residency counters on supported Intel Atom (Silvermont) and
	Intel Core processors. All counters are raw: a reader takes two samples
	and uses the difference.
*/


#define INTEL_ENERGY_DEVICE			"/dev/power/intel_energy"
#define INTEL_ENERGY_MAX_CPUS		32


enum {
	INTEL_ENERGY_GET_SAMPLE = B_DEVICE_OP_CODES_END + 20102
};


enum {
	INTEL_ENERGY_HAS_PP1		= 1u << 0,
	INTEL_ENERGY_HAS_DRAM		= 1u << 1,
	INTEL_ENERGY_HAS_PKG_C2		= 1u << 2,
	INTEL_ENERGY_HAS_PKG_C3		= 1u << 3,
	INTEL_ENERGY_HAS_PKG_C6		= 1u << 4,
	INTEL_ENERGY_HAS_PKG_C7		= 1u << 5,
	INTEL_ENERGY_HAS_PKG_C8		= 1u << 6,
	INTEL_ENERGY_HAS_PKG_C10	= 1u << 7,
	INTEL_ENERGY_HAS_CORE_C3	= 1u << 8,
	INTEL_ENERGY_HAS_CORE_C6	= 1u << 9,
	INTEL_ENERGY_HAS_CORE_C7	= 1u << 10
};


typedef struct intel_energy_sample {
	uint32	cpu_count;
	uint32	energy_unit_nj;		// nanojoule per energy counter step
	uint32	flags;				// INTEL_ENERGY_HAS_* bitmask

	uint32	package_energy;		// MSR_PKG_ENERGY_STATUS, wraps at 32 bits
	uint32	cores_energy;		// MSR_PP0_ENERGY_STATUS, wraps at 32 bits
	uint32	gpu_energy;			// MSR_PP1_ENERGY_STATUS, wraps at 32 bits
	uint32	dram_energy;		// MSR_DRAM_ENERGY_STATUS, wraps at 32 bits
	uint32	_reserved;			// explicit alignment padding before uint64

	uint64	package_tsc;		// time stamp counter of CPU 0
	uint64	package_c2;			// MSR_PKG_C2_RESIDENCY, TSC ticks
	uint64	package_c3;			// MSR_PKG_C3_RESIDENCY, TSC ticks
	uint64	package_c6;			// MSR_PKG_C6_RESIDENCY, TSC ticks
	uint64	package_c7;			// MSR_PKG_C7_RESIDENCY, TSC ticks
	uint64	package_c8;			// MSR_PKG_C8_RESIDENCY, TSC ticks
	uint64	package_c10;		// MSR_PKG_C10_RESIDENCY, TSC ticks

	uint64	core_tsc[INTEL_ENERGY_MAX_CPUS];
	uint64	core_c3[INTEL_ENERGY_MAX_CPUS];		// MSR_CORE_C3_RESIDENCY
	uint64	core_c6[INTEL_ENERGY_MAX_CPUS];		// MSR_CORE_C6_RESIDENCY
	uint64	core_c7[INTEL_ENERGY_MAX_CPUS];		// MSR_CORE_C7_RESIDENCY
	uint32	core_mhz[INTEL_ENERGY_MAX_CPUS];	// from IA32_PERF_STATUS
} intel_energy_sample;


#endif	// _INTEL_ENERGY_H
