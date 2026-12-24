/*
 * Copyright 2019-2022 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <KernelExport.h>
#include <arch/platform.h>
#include <arch_cpu.h>
#include <arm64_system_time.h>
#include <boot/kernel_args.h>
#include <boot_item.h>

#include <string.h>

extern "C" {
#include <libfdt_env.h>
#include <fdt.h>
#include <libfdt.h>
}


void *gFDT = NULL;
phys_addr_t sACPIRootPointer = 0;
static addr_range sCacheableMemoryRanges[MAX_CACHEABLE_MEMORY_RANGES];


/*!	Whether the device tree marks the generic timer with Allwinner A64
	erratum UNKNOWN1, as Linux checks it. The A64 cannot be told from its
	CPU (a stock Cortex-A53). Without a device tree (ACPI) it is false.
*/
static bool
has_counter_erratum(const void* fdt)
{
	if (fdt == NULL || fdt_check_header(fdt) != 0)
		return false;

	for (int node = fdt_node_offset_by_compatible(fdt, -1, "arm,armv8-timer");
			node >= 0;
			node = fdt_node_offset_by_compatible(fdt, node, "arm,armv8-timer")) {
		if (fdt_getprop(fdt, node, "allwinner,erratum-unknown1", NULL) != NULL)
			return true;
	}
	return false;
}


status_t
arch_platform_init(struct kernel_args *kernelArgs)
{
	gFDT = kernelArgs->arch_args.fdt;

	// Before debug_init(), the first user of system_time(); the other CPUs
	// are still parked in smp_trap_non_boot_cpus().
	arm64_init_system_time_conversion(READ_SPECIALREG(CNTFRQ_EL0),
		&__arm64_system_time_conversion);
	__arm64_system_time_conversion.counter_erratum = has_counter_erratum(gFDT);
	return B_OK;
}


status_t
arch_platform_init_post_vm(struct kernel_args *kernelArgs)
{
	if (kernelArgs->arch_args.acpi_root) {
		sACPIRootPointer = kernelArgs->arch_args.acpi_root.Get();
		add_boot_item("ACPI_ROOT_POINTER", &sACPIRootPointer, sizeof(sACPIRootPointer));
	}

	// The ACPI module needs to know which physical memory it may map
	// cacheable (see AcpiOsMapMemory()).
	uint32 count = min_c(kernelArgs->arch_args.num_cacheable_memory_ranges,
		(uint32)MAX_CACHEABLE_MEMORY_RANGES);
	if (count > 0) {
		memcpy(sCacheableMemoryRanges,
			kernelArgs->arch_args.cacheable_memory_range,
			count * sizeof(addr_range));
		add_boot_item("CACHEABLE_MEMORY_RANGES", sCacheableMemoryRanges,
			count * sizeof(addr_range));
	}

	return B_OK;
}


status_t
arch_platform_init_post_thread(struct kernel_args *kernelArgs)
{
	return B_OK;
}
