/*
 * Copyright 2007, François Revol, revol@free.fr.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2003-2005, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2001, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <KernelExport.h>
#include <driver_settings.h>

#include <arch/cpu.h>
#include <cpu.h>
#include <debug.h>
#include <boot/kernel_args.h>
#include <kernel.h>
#include <thread.h>
#include <vm/vm.h>
#include <vm/VMAddressSpace.h>
#include <vm/VMTranslationMap.h>


bool gARMHasVFPD32 = true;


void arch_int_init_secondary_cpu(int32 cpu);
status_t arm_l2_cache_init(kernel_args* args);


status_t
arch_cpu_preboot_init_percpu(kernel_args *args, int curr_cpu)
{
	// Haiku does not use ASIDs: user mappings are not global and are tagged
	// with CONTEXTIDR.ASID, which the firmware may have left non-zero
	asm volatile ("mcr p15, 0, %0, c13, c0, 1" : : "r" (0));
	asm volatile ("isb");

	return B_OK;
}


status_t
arch_cpu_init_percpu(kernel_args *args, int curr_cpu)
{
	// the boot CPU sets its exceptions up in arch_int_init()
	if (curr_cpu != 0)
		arch_int_init_secondary_cpu(curr_cpu);

	// Branch prediction: the firmware switches it on for the boot CPU only,
	// the others come out of reset without; a busy loop then runs about
	// three times slower on them
	uint32 control;
	asm volatile("mrc p15, 0, %0, c1, c0, 0" : "=r" (control));
	if ((control & (1 << 11)) == 0) {
		asm volatile("mcr p15, 0, %0, c7, c5, 6; dsb; isb" : : "r" (0));
			// BPIALL
		asm volatile("mcr p15, 0, %0, c1, c0, 0; isb"
			: : "r" (control | (1 << 11)));
	}

	// MVFR0[3:0]: 1 = 16 double registers (VFPv3-D16, e.g. Tegra 2), 2 = 32
	gARMHasVFPD32 = (arm_get_mvfr0() & 0xf) == 2;

	return B_OK;
}


status_t
arch_cpu_init(kernel_args *args)
{
	// one package of single threaded cores, as on all ARMv7 multiprocessors
	for (uint32 i = 0; i < args->num_cpus; i++) {
		cpu_ent* cpu = &gCPU[i];
		cpu->topology_id[CPU_TOPOLOGY_PACKAGE] = 0;
		cpu->topology_id[CPU_TOPOLOGY_CORE] = i;
		cpu->topology_id[CPU_TOPOLOGY_SMT] = 0;
	}
	return B_OK;
}


// NVIDIA Tegra power management controller: a write of MAIN_RST to its
// control register resets the whole chip
#define TEGRA_PMC_CNTRL				0x00
#define TEGRA_PMC_CNTRL_MAIN_RST	(1 << 4)

static volatile uint32* sTegraPMC;
// A reboot resets the chip. With U-Boot installed on its eMMC, the Toshiba
// AC100 comes back to Haiku from there. When U-Boot is loaded over USB (RCM)
// instead, a chip reset starts the stock bootloader: "arm_reboot_resets
// false" in the kernel settings then switches the machine off on a reboot.
static bool sRebootResets = true;

extern "C" void arm_tegra_prepare_reset(void);

// set by the driver that can switch the machine off, like the embedded
// controller of the Toshiba AC100
extern "C" {
void (*gArmPowerOffHook)(void) = NULL;
}


status_t
arch_cpu_init_post_vm(kernel_args *args)
{
	arm_l2_cache_init(args);

	void* settings = load_driver_settings("kernel");
	sRebootResets = get_driver_boolean_parameter(settings, "arm_reboot_resets",
		true, true);
	unload_driver_settings(settings);

	if (args->arch_args.pmc.start != 0) {
		void* address;
		area_id area = map_physical_memory("tegra pmc",
			args->arch_args.pmc.start & ~(phys_addr_t)(B_PAGE_SIZE - 1),
			B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
		if (area >= B_OK) {
			sTegraPMC = (volatile uint32*)((addr_t)address
				+ (args->arch_args.pmc.start & (B_PAGE_SIZE - 1)));
		}
	}

	return B_OK;
}


status_t
arch_cpu_init_post_modules(kernel_args *args)
{
	return B_OK;
}


status_t
arch_cpu_shutdown(bool reboot)
{
	// The hook needs its driver's threads, which do not run in the kernel
	// debugger: a reboot from there always resets the chip.
	bool canPowerOff = gArmPowerOffHook != NULL && !debug_debugger_running();

	if (reboot && !sRebootResets && canPowerOff) {
		dprintf("reboot: switching off instead (\"arm_reboot_resets false\" "
			"in the kernel settings)\n");
		reboot = false;
	}

	if (reboot && sTegraPMC != NULL) {
		arm_tegra_prepare_reset();
		disable_interrupts();
		sTegraPMC[TEGRA_PMC_CNTRL / 4] |= TEGRA_PMC_CNTRL_MAIN_RST;
		spin(100000);
	}

	if (!reboot && canPowerOff)
		gArmPowerOffHook();

	while(1)
		arch_cpu_idle();

	// never reached
	return B_ERROR;
}


/*!	Writes back and discards the whole level 1 data cache of the current CPU,
	e.g. before memory that was cached is accessed through a non-cacheable
	mapping, so that no dirty line can be evicted over it later.
*/
void
arm_clean_invalidate_dcache_all(void)
{
	asm volatile ("mcr p15, 2, %0, c0, c0, 0" : : "r" (0));
	asm volatile ("isb");
	uint32 ccsidr;
	asm volatile ("mrc p15, 1, %0, c0, c0, 0" : "=r" (ccsidr));

	uint32 lineShift = (ccsidr & 7) + 4;
	uint32 ways = ((ccsidr >> 3) & 0x3ff) + 1;
	uint32 sets = ((ccsidr >> 13) & 0x7fff) + 1;
	uint32 wayShift = ways > 1 ? __builtin_clz(ways - 1) : 0;

	dsb();
	for (uint32 way = 0; way < ways; way++) {
		for (uint32 set = 0; set < sets; set++) {
			// DCCISW: clean and invalidate by set/way
			uint32 value = (way << wayShift) | (set << lineShift);
			asm volatile ("mcr p15, 0, %0, c7, c14, 2" : : "r" (value)
				: "memory");
		}
	}
	dsb();
}


static addr_t
dcache_line_size()
{
	// CTR.DminLine: the smallest data cache line, in words
	uint32 ctr;
	asm volatile ("mrc p15, 0, %0, c0, c0, 1" : "=r" (ctr));
	return 4 << ((ctr >> 16) & 0xf);
}


static void
invalidate_icaches()
{
	// ICIALLUIS and BPIALLIS: the instruction caches and branch predictors
	// of every CPU
	asm volatile ("mcr p15, 0, %0, c7, c1, 0" : : "r" (0) : "memory");
	asm volatile ("mcr p15, 0, %0, c7, c1, 6" : : "r" (0) : "memory");
	dsb();
	isb();
}


/*!	Makes the code just written at \a address visible to the instruction
	fetches, as clear_caches() asks for it (a JIT does, after it wrote code
	through the data cache): the data cache lines of the range are cleaned to
	the point of unification by address, then the instruction caches and
	branch predictors are invalidated. Invalidating the instruction cache
	alone could let the CPU fetch the old code from memory while the new one
	is still in the data cache.
	The range may be a userland one, which the caller does not vouch for.
	Only the pages mapped in it are cleaned, without faulting the others in:
	a page that is not mapped has no lines at this address, and when it gets
	mapped executable, arm_sync_icache_page() makes it coherent.
*/
void
arch_cpu_sync_icache(void *address, size_t len)
{
	addr_t start = (addr_t)address;
	addr_t end = start + len;
	if (end < start)
		end = ~(addr_t)0;
	if (IS_USER_ADDRESS(start) && end > (addr_t)USER_TOP + 1)
		end = (addr_t)USER_TOP + 1;

	VMAddressSpace* addressSpace = IS_USER_ADDRESS(start)
		? VMAddressSpace::GetCurrent() : VMAddressSpace::GetKernel();
	if (addressSpace == NULL)
		return;
	VMTranslationMap* map = addressSpace->TranslationMap();

	Thread* thread = thread_get_current_thread();
	void (*noFaultHandler)(void) = NULL;
	void (**faultHandler)(void) = thread != NULL
		? &thread->fault_handler : &noFaultHandler;
	const addr_t lineSize = dcache_line_size();

	dsb();
	while (start < end) {
		addr_t pageEnd = ROUNDDOWN(start, B_PAGE_SIZE) + B_PAGE_SIZE;
		if (pageEnd > end || pageEnd == 0)
			pageEnd = end;

		phys_addr_t physicalAddress;
		uint32 flags = 0;
		map->Lock();
		status_t status = map->Query(start, &physicalAddress, &flags);
		map->Unlock();
		if (status == B_OK && (flags & PAGE_PRESENT) != 0) {
			// should the page be unmapped meanwhile, the fault handler
			// ends its cleaning
			arm_clean_dcache_range_pou(start, pageEnd, lineSize,
				faultHandler);
		}
		start = pageEnd;
	}
	dsb();
	addressSpace->Put();

	invalidate_icaches();
}


/*!	Makes the code in a physical page visible to the instruction fetches of
	every CPU. The page may just have been written through a data cache (by
	the file cache when a file is written and then mapped, a loader or a JIT),
	and the instruction caches may still hold what was at this address before.
	The page is cleaned to the point of unification by address, which on a
	multiprocessor is carried out by the other CPUs too, then the instruction
	caches and branch predictors of all CPUs are invalidated.
	The calling thread must be pinned to its CPU.
*/
void
arm_sync_icache_page(phys_addr_t physicalAddress)
{
	addr_t virtualAddress;
	void* handle;
	if (vm_get_physical_page_current_cpu(physicalAddress, &virtualAddress,
			&handle) != B_OK) {
		panic("arm_sync_icache_page(): could not map page %#" B_PRIxPHYSADDR,
			physicalAddress);
		return;
	}

	// a page mapped by the kernel does not fault
	void (*noFaultHandler)(void) = NULL;
	dsb();
	arm_clean_dcache_range_pou(virtualAddress, virtualAddress + B_PAGE_SIZE,
		dcache_line_size(), &noFaultHandler);
	dsb();
	vm_put_physical_page_current_cpu(virtualAddress, handle);

	invalidate_icaches();
}


void
arch_cpu_invalidate_TLB_page(addr_t page)
{
	// ensure visibility of the update to translation table walks
	dsb();

	// TLBIMVAAIS(page): for all ASIDs, user mappings are not global
	asm volatile ("mcr p15, 0, %0, c8, c3, 3"
		: : "r" (page));

	// ensure completion of TLB invalidation
	dsb();
	isb();
}

void
arch_cpu_invalidate_tlb_range(intptr_t, addr_t start, addr_t end)
{
	// ensure visibility of the update to translation table walks
	dsb();

	// TLBIMVAAIS: by address for all ASIDs (user mappings are not global),
	// on all CPUs (early during boot the others ignore the ICIs)
	int32 num_pages = end / B_PAGE_SIZE - start / B_PAGE_SIZE;
	while (num_pages-- >= 0) {
		asm volatile ("mcr p15, 0, %[c8format], c8, c3, 3"
			: : [c8format] "r" (start) );
		start += B_PAGE_SIZE;
	}

	// ensure completion of TLB invalidation
	dsb();
	isb();
}


void
arch_cpu_invalidate_tlb_list(intptr_t, addr_t pages[], int num_pages)
{
	// ensure visibility of the update to translation table walks
	dsb();

	// TLBIMVAAIS: by address for all ASIDs (user mappings are not global),
	// on all CPUs (early during boot the others ignore the ICIs)
	for (int i = 0; i < num_pages; i++) {
		asm volatile ("mcr p15, 0, %[c8format], c8, c3, 3":
			: [c8format] "r" (pages[i]) );
	}

	// ensure completion of TLB invalidation
	dsb();
	isb();
}


/*!	Drops all TLB entries of all CPUs (TLBIALLIS): the other CPUs may hold
	translations of kernel mappings that changed, e.g. while they wait for
	the boot CPU early during boot, ignoring the ICIs.
*/
void
arch_cpu_global_tlb_invalidate(void)
{
	// ensure visibility of the update to translation table walks
	dsb();

	asm volatile ("mcr p15, 0, %0, c8, c3, 0" : : "r" (0) : "memory");

	// ensure completion of TLB invalidation
	dsb();
	isb();
}


/*!	Drops all TLB entries of the current CPU only (TLBIALL). */
void
arm_local_tlb_invalidate(void)
{
	dsb();
	asm volatile ("mcr p15, 0, %0, c8, c7, 0" : : "r" (0) : "memory");
	dsb();
	isb();
}


void
arch_cpu_user_tlb_invalidate(intptr_t)
{
	// User mappings are not tagged with an ASID, so drop all TLB entries;
	// every CPU running the address space gets this through an ICI
	arm_local_tlb_invalidate();
}
