/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _INTEL_ENERGY_LOGIC_H
#define _INTEL_ENERGY_LOGIC_H


#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stdint.h>


typedef enum intel_energy_arch {
	INTEL_ENERGY_ARCH_NONE = 0,
	INTEL_ENERGY_ARCH_SILVERMONT,
	INTEL_ENERGY_ARCH_CORE
} intel_energy_arch;


enum {
	INTEL_ENERGY_CAP_PP1		= 1u << 0,
	INTEL_ENERGY_CAP_DRAM		= 1u << 1,
	INTEL_ENERGY_CAP_PKG_C2		= 1u << 2,
	INTEL_ENERGY_CAP_PKG_C3		= 1u << 3,
	INTEL_ENERGY_CAP_PKG_C6_3F9	= 1u << 4,
	INTEL_ENERGY_CAP_PKG_C6_3FA	= 1u << 5,
	INTEL_ENERGY_CAP_PKG_C7		= 1u << 6,
	INTEL_ENERGY_CAP_PKG_C8		= 1u << 7,
	INTEL_ENERGY_CAP_PKG_C10	= 1u << 8,
	INTEL_ENERGY_CAP_CORE_C3	= 1u << 9,
	INTEL_ENERGY_CAP_CORE_C6	= 1u << 10,
	INTEL_ENERGY_CAP_CORE_C7	= 1u << 11
};


typedef struct intel_energy_model_info {
	intel_energy_arch	arch;
	uint32_t			flags;
} intel_energy_model_info;


bool		intel_energy_lookup_model(uint32_t family, uint8_t model,
				intel_energy_model_info* out);
bool		intel_energy_unit_nj(intel_energy_arch arch, uint32_t esu,
				uint32_t* outNj);
uint32_t	intel_energy_delta_u32(uint32_t previous, uint32_t current);
uint32_t	intel_energy_power_mw(uint32_t energyDelta, uint32_t energyUnitNj,
				uint64_t elapsedUs);
uint32_t	intel_energy_residency_tenths(uint64_t stateDelta,
				uint64_t tscDelta);


#endif // _INTEL_ENERGY_LOGIC_H
