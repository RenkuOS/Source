/*
 * Copyright 2019 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <OS.h>

#include <arch_cpu.h>
#include <arch/system_info.h>
#include <arm64_system_time.h>
#include <boot/kernel_args.h>
#include <cpu.h>
#include <smp.h>
#include <util/KMessage.h>


static enum cpu_vendor
arm64_cpu_vendor(uint32 midr)
{
	switch (CPU_IMPL(midr)) {
		case CPU_IMPL_ARM:
			return B_CPU_VENDOR_ARM;
		case CPU_IMPL_APPLE:
			return B_CPU_VENDOR_APPLE;
		case CPU_IMPL_QUALCOMM:
			return B_CPU_VENDOR_QUALCOMM;
		default:
			return B_CPU_VENDOR_UNKNOWN;
	}
}


static bool sCanUsePMU;
static uint64 sFrequency[SMP_MAX_CPUS];
static bigtime_t sFrequencyTime[SMP_MAX_CPUS];


/*!	The clock of the calling CPU, measured: the cycle counter of its PMU against
	the generic timer, for about 50 us. 0 if it has no architectural PMU.
	Interrupts are disabled.
*/
static void
measure_frequency(void* _frequency, int cpu)
{
	uint64 pmu = ID_AA64DFR0_PMU_VER(READ_SPECIALREG(ID_AA64DFR0_EL1));
	if (pmu == ID_AA64DFR0_PMU_VER_NONE || pmu == ID_AA64DFR0_PMU_VER_IMPL) {
		*(uint64*)_frequency = 0;
		return;
	}

	// count at EL0, EL1 and, for a kernel that runs there, EL2
	WRITE_SPECIALREG(PMCCFILTR_EL0, 1 << 27);
	WRITE_SPECIALREG(PMCNTENSET_EL0, 1u << 31);
	WRITE_SPECIALREG(PMCR_EL0,
		(READ_SPECIALREG(PMCR_EL0) & ~PMCR_D) | PMCR_E | PMCR_LC);
	arm64_isb();

	uint64 timerFrequency = READ_SPECIALREG(CNTFRQ_EL0);
	bool erratum = __arm64_system_time_conversion.counter_erratum != 0;

	uint64 start = arm64_read_counter(erratum);
	uint64 startCycles = READ_SPECIALREG(PMCCNTR_EL0);
	uint64 ticks;
	do {
		arm64_isb();
		ticks = arm64_read_counter(erratum) - start;
	} while (ticks < timerFrequency / 20000);
	uint64 cycles = READ_SPECIALREG(PMCCNTR_EL0) - startCycles;

	// rounded to MHz
	*(uint64*)_frequency = (cycles * timerFrequency / ticks + 500000)
		/ 1000000 * 1000000;
}


void
arch_fill_topology_node(cpu_topology_node_info* node, int32 cpu)
{
	switch (node->type) {
		case B_TOPOLOGY_ROOT:
			node->data.root.platform = B_CPU_ARM_64;
			break;
		case B_TOPOLOGY_PACKAGE:
			node->data.package.vendor = arm64_cpu_vendor(gCPU[cpu].arch.midr);
			node->data.package.cache_line_size = CACHE_LINE_SIZE;
			node->data.package.isa_level = gCPU[cpu].arch.isa_level;
			break;
		case B_TOPOLOGY_CORE:
			// MIDR_EL1 (implementer, variant, part, revision), decoded by
			// cpu_type.h. No architectural register gives the core clock.
			node->data.core.model = gCPU[cpu].arch.midr;
			node->data.core.default_frequency = 0;
			break;
		default:
			break;
	}
}


status_t
arch_system_info_init(struct kernel_args *args)
{
	// An older EFI loader, which a system update does not replace, leaves
	// MDCR_EL2 as it is: the PMU could trap to EL2, where nothing handles it.
	KMessage bootVolume;
	bootVolume.SetTo(args->boot_volume, args->boot_volume_size);
	sCanUsePMU = bootVolume.GetBool(BOOT_EFI_ARM64_PMU_ENABLED, false);

	return B_OK;
}


status_t
arch_get_frequency(uint64 *frequency, int32 cpu)
{
	if (!sCanUsePMU || gCPU[cpu].disabled) {
		*frequency = 0;
		return B_OK;
	}

	// The result is kept for 100 ms, so that frequent queries cost nothing.
	bigtime_t now = system_time();
	if (atomic_get64(&sFrequencyTime[cpu]) + 100000 < now) {
		uint64 measured;
		call_single_cpu_sync(cpu, &measure_frequency, &measured);
		atomic_set64((int64*)&sFrequency[cpu], measured);
		atomic_set64(&sFrequencyTime[cpu], now);
	}
	*frequency = atomic_get64((int64*)&sFrequency[cpu]);
	return B_OK;
}
