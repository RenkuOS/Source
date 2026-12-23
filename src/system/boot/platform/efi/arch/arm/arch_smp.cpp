/*
 * Copyright 2019-2026, Haiku, Inc. All rights reserved.
 * Released under the terms of the MIT License.
*/


#include "arch_smp.h"

#include <string.h>

#include <KernelExport.h>

#include <kernel.h>
#include <safemode.h>
#include <boot/platform.h>
#include <boot/stage2.h>
#include <boot/menu.h>

#include "arch_enter_kernel.h"
#include "mmu.h"


//#define TRACE_SMP
#ifdef TRACE_SMP
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif


#define PSCI_CPU_ON_32		0x84000003

// NVIDIA Tegra 2: the second CPU waits in reset, with its clock stopped
// (see arch/arm/mach-tegra/platsmp.c in Linux)
#define TEGRA20_CAR_BASE				0x60006000
#define TEGRA_CLK_CPU_CMPLX				0x4c
#define TEGRA_CPU_CLOCK(cpu)			(1U << (8 + (cpu)))
#define TEGRA_RST_CPU_CMPLX_SET			0x340
#define TEGRA_RST_CPU_CMPLX_CLR			0x344
#define TEGRA_CPU_RESET(cpu)			(0x1111U << (cpu))
#define TEGRA20_EVP_CPU_RESET_VECTOR	0x6000f100
#define TEGRA_FLOW_HALT_CPU1_EVENTS		0x14
#define TEGRA_FLOW_CPU1_CSR				0x18

// Cortex-A9 snoop control unit, at the base of the private peripherals
#define SCU_CTRL						0x00
#define SCU_ENABLE						(1U << 0)
#define SCU_DIAGNOSTIC_CONTROL			0x30
#define SCU_DISABLE_MIGRATORY_BIT		(1U << 0)


extern "C" void arch_enter_kernel(uint32_t ttbr, addr_t kernelArgs,
	addr_t kernelEntry, addr_t kernelStackTop);
extern "C" void arch_enter_kernel_secondary(void);
extern "C" void arch_enter_kernel_parameters(void);

extern "C" void clean_dcache_all(void);


static platform_cpu_info sCpus[SMP_MAX_CPUS];
uint32 sCpuCount = 0;

enum psci_method {
	PSCI_NONE,
	PSCI_HVC,
	PSCI_SMC
};
static psci_method sPsciMethod = PSCI_NONE;
static addr_t sTegra20FlowController;


void
arch_smp_register_cpu(platform_cpu_info** cpu)
{
	dprintf("arch_smp_register_cpu()\n");
	uint32 newCount = sCpuCount + 1;
	if (newCount > SMP_MAX_CPUS) {
		*cpu = NULL;
		return;
	}
	*cpu = &sCpus[sCpuCount];
	memset(*cpu, 0, sizeof(platform_cpu_info));
	sCpuCount = newCount;
}


void
arch_smp_set_psci_method(const char* method)
{
	if (strcmp(method, "hvc") == 0)
		sPsciMethod = PSCI_HVC;
	else if (strcmp(method, "smc") == 0)
		sPsciMethod = PSCI_SMC;
}


void
arch_smp_set_tegra20(addr_t flowController)
{
	sTegra20FlowController = flowController;
}


int
arch_smp_get_current_cpu(void)
{
	return 0;
}


static bool
can_start(const platform_cpu_info& cpu)
{
	if (cpu.psci)
		return sPsciMethod != PSCI_NONE;
	return sTegra20FlowController != 0 && cpu.id == 1;
}


void
arch_smp_init_other_cpus(void)
{
	// only CPUs with a known way to start them, numbered 0, 1, ... by
	// MPIDR, as the trampoline takes its CPU number from it
	uint32 count = 1;
	while (count < sCpuCount && count < ENTER_KERNEL_MAX_CPUS
		&& sCpus[count].id == count && can_start(sCpus[count])) {
		count++;
	}
	gKernelArgs.num_cpus = count;

	if (get_safemode_boolean(B_SAFEMODE_DISABLE_SMP, false)) {
		TRACE(("smp disabled per safemode setting\n"));
		gKernelArgs.num_cpus = 1;
	}
	dprintf("smp: %" B_PRIu32 " of %" B_PRIu32 " CPUs usable\n",
		gKernelArgs.num_cpus, sCpuCount);

	for (uint32 i = 1; i < gKernelArgs.num_cpus; i++) {
		void* stack = NULL;
		const size_t size = KERNEL_STACK_SIZE
			+ KERNEL_STACK_GUARD_PAGES * B_PAGE_SIZE;
		if (platform_allocate_region(&stack, size, 0) != B_OK)
			panic("Unable to allocate AP stack");
		memset(stack, 0, size);
		gKernelArgs.cpu_kstack[i].start = fix_address((addr_t)stack);
		gKernelArgs.cpu_kstack[i].size = size;
	}
}


static int32
psci_call(uint32 function, uint32 arg0, uint32 arg1, uint32 arg2)
{
	register uint32 r0 asm("r0") = function;
	register uint32 r1 asm("r1") = arg0;
	register uint32 r2 asm("r2") = arg1;
	register uint32 r3 asm("r3") = arg2;
	if (sPsciMethod == PSCI_HVC) {
		asm volatile(".arch_extension virt\n\thvc #0"
			: "+r" (r0) : "r" (r1), "r" (r2), "r" (r3) : "memory");
	} else {
		asm volatile(".arch_extension sec\n\tsmc #0"
			: "+r" (r0) : "r" (r1), "r" (r2), "r" (r3) : "memory");
	}
	return (int32)r0;
}


/*!	The caches of the CPUs are only kept coherent by the snoop control unit,
	which a firmware running on one CPU may have left off.
*/
static void
enable_scu()
{
	addr_t peripherals;
	asm volatile("mrc p15, 4, %0, c15, c0, 0" : "=r" (peripherals));	// CBAR
	volatile uint32* scu = (volatile uint32*)(peripherals & ~0x1fffUL);

	// Cortex-A9 erratum 764369: data cache maintenance by address may not
	// reach a line that migrated between the CPUs, unless the SCU leaves the
	// migratory bit alone. Linux sets this on every Cortex-A9 MPCore.
	if ((scu[SCU_DIAGNOSTIC_CONTROL / 4] & SCU_DISABLE_MIGRATORY_BIT) == 0) {
		scu[SCU_DIAGNOSTIC_CONTROL / 4] |= SCU_DISABLE_MIGRATORY_BIT;
		asm volatile("dsb" : : : "memory");
		dprintf("smp: SCU migratory bit disabled (erratum 764369)\n");
	}

	if ((scu[SCU_CTRL / 4] & SCU_ENABLE) != 0)
		return;

	scu[SCU_CTRL / 4] |= SCU_ENABLE;
	asm volatile("dsb" : : : "memory");
	clean_dcache_all();
	dprintf("smp: SCU at %#lx enabled\n", (addr_t)scu);
}


static status_t
tegra20_start_cpu(uint32 cpu, addr_t entry)
{
	volatile uint32* car = (volatile uint32*)TEGRA20_CAR_BASE;
	volatile uint32* flow = (volatile uint32*)sTegra20FlowController;

	enable_scu();

	*(volatile uint32*)TEGRA20_EVP_CPU_RESET_VECTOR = entry;
	asm volatile("dsb" : : : "memory");

	// hold it in reset while the flow controller lets it go, then clock it
	// and release the reset
	car[TEGRA_RST_CPU_CMPLX_SET / 4] = TEGRA_CPU_RESET(cpu);
	flow[TEGRA_FLOW_HALT_CPU1_EVENTS / 4] = 0;
	car[TEGRA_CLK_CPU_CMPLX / 4] &= ~TEGRA_CPU_CLOCK(cpu);
	flow[TEGRA_FLOW_CPU1_CSR / 4] = 0;
	asm volatile("dsb" : : : "memory");
	car[TEGRA_RST_CPU_CMPLX_CLR / 4] = TEGRA_CPU_RESET(cpu);
	asm volatile("dsb" : : : "memory");
	return B_OK;
}


static inline uint32*
parameters(void* trampolinePage)
{
	return (uint32*)((addr_t)trampolinePage
		+ ((addr_t)arch_enter_kernel_parameters - (addr_t)arch_enter_kernel));
}


/*!	Starts the other CPUs on the trampoline: they invalidate their caches and
	wait for arch_smp_release_other_cpus(). Returns the number of CPUs that
	are up, the boot CPU included; the kernel arguments must say so.
*/
uint32
arch_smp_start_other_cpus(void* trampolinePage, uint32 ttbr,
	addr_t kernelEntry, addr_t virtKernelArgs)
{
	if (gKernelArgs.num_cpus < 2)
		return 1;

	uint32* params = parameters(trampolinePage);
	params[ENTER_KERNEL_TTBR / 4] = ttbr;
	params[ENTER_KERNEL_ARGS / 4] = virtKernelArgs;
	params[ENTER_KERNEL_ENTRY / 4] = kernelEntry;
	params[ENTER_KERNEL_GO / 4] = 0;
	params[ENTER_KERNEL_DIAGNOSTIC / 4] = 0;
	if (!sCpus[1].psci) {
		// Started by us (Tegra 2), in the secure state: pass the boot CPU's
		// errata workarounds on to the others, see arch_enter_kernel_secondary
		uint32 midr;
		asm volatile("mrc p15, 0, %0, c0, c0, 0" : "=r" (midr));
		if ((midr & 0xff0ffff0) == 0x410fc090) {
			uint32 diagnostic;
			asm volatile("mrc p15, 0, %0, c15, c0, 1" : "=r" (diagnostic));
			params[ENTER_KERNEL_DIAGNOSTIC / 4] = diagnostic;
			dprintf("smp: Cortex-A9 diagnostic register %#" B_PRIx32
				", passed on to the other CPUs\n", diagnostic);
		}
	}
	for (uint32 i = 0; i < ENTER_KERNEL_MAX_CPUS; i++) {
		params[ENTER_KERNEL_STACKS / 4 + i] = i < gKernelArgs.num_cpus
			? gKernelArgs.cpu_kstack[i].start + gKernelArgs.cpu_kstack[i].size
			: 0;
		params[ENTER_KERNEL_STARTED / 4 + i] = 0;
	}
	// the other CPUs start with their caches off
	clean_dcache_all();

	addr_t entry = (addr_t)trampolinePage
		+ ((addr_t)arch_enter_kernel_secondary - (addr_t)arch_enter_kernel);
	volatile uint32* started = &params[ENTER_KERNEL_STARTED / 4];

	uint32 count = 1;
	for (; count < gKernelArgs.num_cpus; count++) {
		if (sCpus[count].psci) {
			int32 result = psci_call(PSCI_CPU_ON_32, sCpus[count].id, entry,
				0);
			if (result != 0) {
				dprintf("smp: CPU %" B_PRIu32 " did not start: PSCI error %"
					B_PRId32 "\n", count, result);
				break;
			}
		} else
			tegra20_start_cpu(count, entry);

		// it writes with its caches off: drop our copy of the line
		bool up = false;
		for (int32 i = 0; i < 20000000 && !up; i++) {
			asm volatile("mcr p15, 0, %0, c7, c6, 1" : : "r" (started)
				: "memory");	// DCIMVAC
			asm volatile("dsb" : : : "memory");
			up = started[count] != 0;
		}
		if (!up) {
			dprintf("smp: CPU %" B_PRIu32 " did not come up\n", count);
			break;
		}
	}
	dprintf("smp: %" B_PRIu32 " CPUs up\n", count);
	return count;
}


/*!	Lets the other CPUs enter the kernel, once the kernel arguments are in
	place.
*/
void
arch_smp_release_other_cpus(void* trampolinePage)
{
	uint32* params = parameters(trampolinePage);
	params[ENTER_KERNEL_GO / 4] = 1;
	clean_dcache_all();
	asm volatile("dsb\n\tsev" : : : "memory");
}


void
arch_smp_boot_other_cpus(addr_t pml4, uint64 kernelEntry, addr_t virtKernelArgs)
{
	// see arch_smp_start_other_cpus()
}


void
arch_smp_add_safemode_menus(Menu *menu)
{
	MenuItem *item;

	if (gKernelArgs.num_cpus < 2)
		return;

	item = new(nothrow) MenuItem("Disable SMP");
	menu->AddItem(item);
	item->SetData(B_SAFEMODE_DISABLE_SMP);
	item->SetType(MENU_ITEM_MARKABLE);
	item->SetHelpText("Disables all but one CPU core.");
}


void
arch_smp_init(void)
{
}
