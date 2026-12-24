/*
 * Copyright 2007, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 * 		François Revol <revol@free.fr>
 *
 * Copyright 2006, Ingo Weinhold <bonefish@cs.tu-berlin.de>.
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include <KernelExport.h>
#include <OS.h>

#include <arch_cpu.h>
#include <arch/system_info.h>
#include <boot/kernel_args.h>


static cpu_vendor sCPUVendor = B_CPU_VENDOR_UNKNOWN;
static uint32 sMIDR;
static uint64 sCPUFrequency;


static uint32
read_cycle_counter()
{
	uint32 cycles;
	asm volatile ("mrc p15, 0, %0, c9, c13, 0" : "=r" (cycles));
	return cycles;
}


/*!	Measures the clock of the CPU with the cycle counter of its performance
	monitor, against the system timer. Done when it is first asked for, as
	the timer does not run yet when the system info is initialized.
*/
static uint64
measure_cpu_frequency()
{
	// enable and reset the cycle counter (PMCR.E, PMCR.C), count every
	// cycle (PMCR.D clear) and enable it (PMCNTENSET bit 31)
	uint32 control;
	asm volatile ("mrc p15, 0, %0, c9, c12, 0" : "=r" (control));
	control = (control & ~(1 << 3)) | (1 << 0) | (1 << 2);
	asm volatile ("mcr p15, 0, %0, c9, c12, 0" : : "r" (control));
	asm volatile ("mcr p15, 0, %0, c9, c12, 1" : : "r" (1U << 31));
	asm volatile ("isb");

	cpu_status state = disable_interrupts();
	bigtime_t start = system_time();
	uint32 startCycles = read_cycle_counter();
	while (system_time() - start < 10000)
		;
	uint32 cycles = read_cycle_counter() - startCycles;
	bigtime_t elapsed = system_time() - start;
	restore_interrupts(state);

	if (elapsed <= 0)
		return 0;
	return (uint64)cycles * 1000000 / elapsed;
}


/*!	For the drivers that change the CPU clock: the frequency to report from
	now on, instead of the one measured once.
*/
extern "C" void
arm_set_cpu_frequency(uint64 frequency)
{
	sCPUFrequency = frequency;
}


static uint64
cpu_frequency()
{
	if (sCPUFrequency == 0)
		sCPUFrequency = measure_cpu_frequency();
	return sCPUFrequency;
}


status_t
arch_get_system_info(system_info *info, size_t size)
{
	return B_OK;
}


void
arch_fill_topology_node(cpu_topology_node_info* node, int32 cpu)
{
	switch (node->type) {
		case B_TOPOLOGY_ROOT:
			node->data.root.platform = B_CPU_ARM;
			break;

		case B_TOPOLOGY_PACKAGE:
			node->data.package.vendor = sCPUVendor;
			node->data.package.cache_line_size = CACHE_LINE_SIZE;
			break;

		case B_TOPOLOGY_CORE:
			node->data.core.model = sMIDR;
			node->data.core.default_frequency = cpu_frequency();
			break;

		default:
			break;
	}
}


status_t
arch_system_info_init(struct kernel_args *args)
{
	asm volatile ("mrc p15, 0, %0, c0, c0, 0" : "=r" (sMIDR));

	// implementer codes, as in the MIDR
	switch (sMIDR >> 24) {
		case 0x41:
			sCPUVendor = B_CPU_VENDOR_ARM;
			break;
		case 0x42:
			sCPUVendor = B_CPU_VENDOR_BROADCOM;
			break;
		case 0x4e:
			sCPUVendor = B_CPU_VENDOR_NVIDIA;
			break;
		case 0x51:
			sCPUVendor = B_CPU_VENDOR_QUALCOMM;
			break;
		case 0x56:
			sCPUVendor = B_CPU_VENDOR_MARVELL;
			break;
		default:
			break;
	}
	return B_OK;
}


status_t
arch_get_frequency(uint64 *frequency, int32 cpu)
{
	*frequency = cpu_frequency();
	return B_OK;
}
