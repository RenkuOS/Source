/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure Intel RAPL model classification, unit conversion, and counter delta
 * helpers. No kernel headers or floating-point instructions are used so this
 * module is safe in kernel context and unit-testable on the host.
 */


#include "intel_energy_logic.h"

#include <stddef.h>


static const uint32_t kLegacyCoreCStateFlags
	= INTEL_ENERGY_CAP_PKG_C2
	| INTEL_ENERGY_CAP_PKG_C3
	| INTEL_ENERGY_CAP_PKG_C6_3F9
	| INTEL_ENERGY_CAP_PKG_C7
	| INTEL_ENERGY_CAP_CORE_C3
	| INTEL_ENERGY_CAP_CORE_C6
	| INTEL_ENERGY_CAP_CORE_C7;

static const uint32_t kModernCoreCStateFlags
	= INTEL_ENERGY_CAP_PKG_C2
	| INTEL_ENERGY_CAP_PKG_C6_3F9
	| INTEL_ENERGY_CAP_PKG_C8
	| INTEL_ENERGY_CAP_PKG_C10
	| INTEL_ENERGY_CAP_CORE_C6;


bool
intel_energy_lookup_model(uint32_t family, uint8_t model,
	intel_energy_model_info* out)
{
	if (out == NULL)
		return false;

	out->arch = INTEL_ENERGY_ARCH_NONE;
	out->flags = 0;

	if (family != 6)
		return false;

	switch (model) {
		// Silvermont Atom (Intel SDM Vol. 4, Table 2-8)
		case 0x37:
		case 0x4a:
		case 0x5a:
		case 0x5d:
			out->arch = INTEL_ENERGY_ARCH_SILVERMONT;
			out->flags = INTEL_ENERGY_CAP_PKG_C6_3FA
				| INTEL_ENERGY_CAP_CORE_C6;
			return true;

		// Sandy Bridge / Ivy Bridge client (omit PP1: Xeon E3 SKUs share IDs)
		case 0x2a:
		case 0x3a:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kLegacyCoreCStateFlags;
			return true;

		// Haswell S/H desktop (omit PP1: Xeon E3-1200 v3 without iGPU)
		case 0x3c:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kLegacyCoreCStateFlags | INTEL_ENERGY_CAP_DRAM;
			return true;

		// Haswell-H Crystalwell / Broadwell-H (all SKUs carry iGPU)
		case 0x46:
		case 0x47:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kLegacyCoreCStateFlags | INTEL_ENERGY_CAP_PP1
				| INTEL_ENERGY_CAP_DRAM;
			return true;

		// Mobile U/Y: Haswell-ULT, Broadwell-U, Skylake-U/Y,
		// Kaby/Whiskey/Amber Lake-U/Y, Comet Lake-U (all SKUs carry iGPU)
		case 0x45:
		case 0x3d:
		case 0x4e:
		case 0x8e:
		case 0xa6:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kLegacyCoreCStateFlags | INTEL_ENERGY_CAP_PP1
				| INTEL_ENERGY_CAP_DRAM | INTEL_ENERGY_CAP_PKG_C8
				| INTEL_ENERGY_CAP_PKG_C10;
			return true;

		// Skylake / Kaby / Coffee / Comet Lake S/H (omit PP1: F-series & Xeon)
		case 0x5e:
		case 0x9e:
		case 0xa5:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kLegacyCoreCStateFlags | INTEL_ENERGY_CAP_DRAM
				| INTEL_ENERGY_CAP_PKG_C8 | INTEL_ENERGY_CAP_PKG_C10;
			return true;

		// Ice Lake / Tiger Lake / Rocket Lake (no PC3/PC7/DRAM/Core C3)
		case 0x7d:
		case 0x7e:
		case 0x8c:
		case 0x8d:
		case 0xa7:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kModernCoreCStateFlags | INTEL_ENERGY_CAP_CORE_C7;
			return true;

		// Alder Lake / Raptor Lake hybrid (E-cores lack Core C7)
		case 0x97:
		case 0x9a:
		case 0xb7:
		case 0xba:
		case 0xbf:
			out->arch = INTEL_ENERGY_ARCH_CORE;
			out->flags = kModernCoreCStateFlags;
			return true;

		default:
			return false;
	}
}


bool
intel_energy_unit_nj(intel_energy_arch arch, uint32_t esu, uint32_t* outNj)
{
	if (outNj == NULL)
		return false;

	if (arch == INTEL_ENERGY_ARCH_SILVERMONT) {
		// Silvermont: one step is 2^ESU microjoules.
		if (esu > 22)
			return false;
		*outNj = (1U << esu) * 1000U;
		return true;
	}

	if (arch == INTEL_ENERGY_ARCH_CORE) {
		// Intel Core: one step is 1 / 2^ESU joules = 10^9 / 2^ESU nJ.
		if (esu == 0 || esu > 29)
			return false;
		uint64_t half = 1ULL << (esu - 1);
		uint64_t nj = (1000000000ULL + half) >> esu;
		if (nj == 0)
			return false;
		*outNj = (uint32_t)nj;
		return true;
	}

	return false;
}


uint32_t
intel_energy_delta_u32(uint32_t previous, uint32_t current)
{
	return current - previous;
}


uint32_t
intel_energy_power_mw(uint32_t energyDelta, uint32_t energyUnitNj,
	uint64_t elapsedUs)
{
	if (elapsedUs == 0 || energyDelta == 0 || energyUnitNj == 0)
		return 0;

	// 1 nJ / 1 us = 1 mW.
	uint64_t totalNj = (uint64_t)energyDelta * (uint64_t)energyUnitNj;
	uint64_t mw = totalNj / elapsedUs;
	if ((totalNj % elapsedUs) >= (elapsedUs / 2ULL) + (elapsedUs & 1ULL))
		mw++;
	if (mw > UINT32_MAX)
		return UINT32_MAX;
	return (uint32_t)mw;
}


uint32_t
intel_energy_residency_tenths(uint64_t stateDelta, uint64_t tscDelta)
{
	if (tscDelta == 0 || stateDelta == 0)
		return 0;
	if (stateDelta >= tscDelta)
		return 1000;

	uint64_t tenths;
	if (stateDelta <= (UINT64_MAX - tscDelta / 2ULL) / 1000ULL) {
		tenths = (stateDelta * 1000ULL + tscDelta / 2ULL) / tscDelta;
	} else {
		uint64_t scaledState = stateDelta >> 10;
		uint64_t scaledTsc = tscDelta >> 10;
		if (scaledTsc == 0)
			return 0;
		tenths = (scaledState * 1000ULL + scaledTsc / 2ULL) / scaledTsc;
	}

	if (tenths > 1000)
		return 1000;
	return (uint32_t)tenths;
}
