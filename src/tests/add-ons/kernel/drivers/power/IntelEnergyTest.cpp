/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "intel_energy_logic.h"

#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

#define RUN_TEST(fn) \
	do { \
		sTests++; \
		fn(); \
	} while (0)


static void
test_model_lookup_silvermont()
{
	intel_energy_model_info info;
	CHECK(intel_energy_lookup_model(6, 0x37, &info));
	CHECK(info.arch == INTEL_ENERGY_ARCH_SILVERMONT);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C6_3FA) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C6) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PP1) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) == 0);

	CHECK(intel_energy_lookup_model(6, 0x4a, &info));
	CHECK(intel_energy_lookup_model(6, 0x5a, &info));
	CHECK(intel_energy_lookup_model(6, 0x5d, &info));
}


static void
test_model_lookup_core_generations()
{
	intel_energy_model_info info;

	// Sandy Bridge / Ivy Bridge: PC2/3/6/7, Core C3/6/7, no PP1/DRAM/PC8/10
	CHECK(intel_energy_lookup_model(6, 0x2a, &info));
	CHECK(info.arch == INTEL_ENERGY_ARCH_CORE);
	CHECK((info.flags & INTEL_ENERGY_CAP_PP1) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C2) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C3) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C6_3F9) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C7) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C10) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C3) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C6) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C7) != 0);

	// Haswell S/H desktop (0x3c): adds DRAM, omits PP1 (Xeon E3 SKUs)
	CHECK(intel_energy_lookup_model(6, 0x3c, &info));
	CHECK(info.arch == INTEL_ENERGY_ARCH_CORE);
	CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PP1) == 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) == 0);

	// Haswell-H Crystalwell (0x46, MacBookPro11,3) & Broadwell-H (0x47): PP1 + DRAM
	CHECK(intel_energy_lookup_model(6, 0x46, &info));
	CHECK((info.flags & INTEL_ENERGY_CAP_PP1) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) != 0);
	CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) == 0);

	// Mobile U/Y (Haswell-ULT, Broadwell-U, Skylake-U/Y, Kaby/Comet-U): PP1 + DRAM + PC8/10
	const uint8_t mobileModels[] = { 0x45, 0x3d, 0x4e, 0x8e, 0xa6 };
	for (size_t i = 0; i < sizeof(mobileModels); i++) {
		CHECK(intel_energy_lookup_model(6, mobileModels[i], &info));
		CHECK(info.arch == INTEL_ENERGY_ARCH_CORE);
		CHECK((info.flags & INTEL_ENERGY_CAP_PP1) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C10) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C3) != 0);
	}

	// Desktop/H S/H (Skylake/Coffee/Comet): DRAM + PC8/10, no PP1 (F-series)
	const uint8_t desktopModels[] = { 0x5e, 0x9e, 0xa5 };
	for (size_t i = 0; i < sizeof(desktopModels); i++) {
		CHECK(intel_energy_lookup_model(6, desktopModels[i], &info));
		CHECK((info.flags & INTEL_ENERGY_CAP_PP1) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C8) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C10) != 0);
	}

	// Ice Lake / Tiger Lake / Rocket Lake: PC2/6/8/10, Core C6/C7, no PC3/PC7/DRAM/PP1/Core C3
	const uint8_t iclModels[] = { 0x7d, 0x7e, 0x8c, 0x8d, 0xa7 };
	for (size_t i = 0; i < sizeof(iclModels); i++) {
		CHECK(intel_energy_lookup_model(6, iclModels[i], &info));
		CHECK(info.arch == INTEL_ENERGY_ARCH_CORE);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C10) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C6) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C7) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C3) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C7) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PP1) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C3) == 0);
	}

	// Alder Lake / Raptor Lake hybrid: E-cores lack Core C7
	const uint8_t adlModels[] = { 0x97, 0x9a, 0xb7, 0xba, 0xbf };
	for (size_t i = 0; i < sizeof(adlModels); i++) {
		CHECK(intel_energy_lookup_model(6, adlModels[i], &info));
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C6) != 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_CORE_C7) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_PKG_C3) == 0);
		CHECK((info.flags & INTEL_ENERGY_CAP_DRAM) == 0);
	}

	// Unsupported family or model (including Cannon Lake 0x66)
	CHECK(!intel_energy_lookup_model(15, 0x4e, &info));
	CHECK(!intel_energy_lookup_model(6, 0x00, &info));
	CHECK(!intel_energy_lookup_model(6, 0x66, &info));
	CHECK(!intel_energy_lookup_model(6, 0x4e, NULL));
}


static void
test_energy_unit_conversion()
{
	uint32_t unitNj = 0;

	// Silvermont: 2^ESU microjoules
	CHECK(intel_energy_unit_nj(INTEL_ENERGY_ARCH_SILVERMONT, 0, &unitNj));
	CHECK(unitNj == 1000);
	CHECK(intel_energy_unit_nj(INTEL_ENERGY_ARCH_SILVERMONT, 5, &unitNj));
	CHECK(unitNj == 32000);
	CHECK(!intel_energy_unit_nj(INTEL_ENERGY_ARCH_SILVERMONT, 23, &unitNj));

	// Intel Core: 1 / 2^ESU joules (typical ESU=14 -> 61035 nJ, ESU=16 -> 15259 nJ)
	CHECK(intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 14, &unitNj));
	CHECK(unitNj == 61035);
	CHECK(intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 16, &unitNj));
	CHECK(unitNj == 15259);
	// ESU=29 boundary: 10^9 / 2^29 = 1.86 -> 2 nJ
	CHECK(intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 29, &unitNj));
	CHECK(unitNj == 2);
	CHECK(!intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 0, &unitNj));
	CHECK(!intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 30, &unitNj));
	CHECK(!intel_energy_unit_nj(INTEL_ENERGY_ARCH_NONE, 14, &unitNj));
	CHECK(!intel_energy_unit_nj(INTEL_ENERGY_ARCH_CORE, 14, NULL));
}


static void
test_delta_power_and_residency()
{
	// 32-bit wrap-around
	CHECK(intel_energy_delta_u32(0xFFFFFFF0U, 0x00000010U) == 0x20U);
	CHECK(intel_energy_delta_u32(100U, 250U) == 150U);

	// 16384 ticks * 61035 nJ / 1,000,000 us ~= 1000 mW (1.0 W)
	uint32_t mw = intel_energy_power_mw(16384U, 61035U, 1000000ULL);
	CHECK(mw >= 999 && mw <= 1001);

	// Zero elapsed time -> 0 mW (no divide by zero)
	CHECK(intel_energy_power_mw(16384U, 61035U, 0ULL) == 0);

	// Saturation on extreme delta / tiny elapsedUs (no 32-bit truncation)
	CHECK(intel_energy_power_mw(UINT32_MAX, 61035U, 1ULL) == UINT32_MAX);
	// UINT64_MAX elapsedUs rounding does not wrap
	CHECK(intel_energy_power_mw(1U, 1U, UINT64_MAX) == 0);

	// Residency percentage in tenths of a percent (0..1000)
	CHECK(intel_energy_residency_tenths(5000ULL, 10000ULL) == 500);
	CHECK(intel_energy_residency_tenths(0ULL, 10000ULL) == 0);
	CHECK(intel_energy_residency_tenths(12000ULL, 10000ULL) == 1000);
	CHECK(intel_energy_residency_tenths(5000ULL, 0ULL) == 0);

	// Large TSC delta where stateDelta * 1000 + tscDelta / 2 would overflow uint64_t
	CHECK(intel_energy_residency_tenths(15000000000000000ULL,
		10000000000000000000ULL) == 2);
}


int
main()
{
	RUN_TEST(test_model_lookup_silvermont);
	RUN_TEST(test_model_lookup_core_generations);
	RUN_TEST(test_energy_unit_conversion);
	RUN_TEST(test_delta_power_and_residency);

	printf("IntelEnergyTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
