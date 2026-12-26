/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	The espfix stacks: IRET to a 16-bit stack segment loads only bits 0-15 of
	RSP, and leaves the other bits of the stack pointer it ran on. So
	x86_64_espfix_iret (interrupts.S) runs that IRET on a stack whose address
	has the user RSP's bits 16-31: this CPU's espfix stack page, mapped at an
	address for each of their 65536 values.

	A region of 4 GB, aligned to 4 GB, serves 16 CPUs: each 64 KB window of it
	maps the stack pages of the 16 CPUs one after the other, so a CPU's page is
	at the same offset in every window. One page table describes the 32 windows
	of 2 MB, every entry of the region's page directories points to it, and
	only the stack pages take memory besides: for 16 CPUs 21 pages.
*/


#include <cpu.h>
#include <smp.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/VMAddressSpace.h>

#include "paging/64bit/X86PagingMethod64Bit.h"
#include "paging/x86_physical_page_mapper.h"


static const size_t kRegionSize = 1ull << 32;
static const size_t kWindowSize = 1 << 16;
static const uint32 kCPUsPerRegion = kWindowSize / B_PAGE_SIZE;

// Where the IRET frame goes in a stack page: 16-byte aligned, so that the CPU
// pushes the frame of a fault of that IRET right below it.
static const size_t kFrameOffset = B_PAGE_SIZE - 64;


static void
invalidate_tlb(void*, int)
{
	arch_cpu_global_tlb_invalidate();
}


void
x86_64_espfix_init()
{
	const uint32 cpuCount = smp_get_num_cpus();
	const uint32 regionCount = (cpuCount + kCPUsPerRegion - 1) / kCPUsPerRegion;

	void* address;
	status_t status = vm_reserve_address_range(VMAddressSpace::KernelID(),
		&address, B_ANY_KERNEL_BLOCK_ADDRESS, regionCount * kRegionSize, 0);
	if (status != B_OK)
		panic("espfix: no room for the stacks: %s", strerror(status));
	const addr_t base = (addr_t)address;
	if (base % kRegionSize != 0)
		panic("espfix: the stacks are at %#" B_PRIxADDR, base);

	// A stack page per CPU, a page table and the page directories of 4 GB per
	// region, and in case a page directory pointer table.
	vm_page_reservation reservation;
	vm_page_reserve_pages(&reservation, cpuCount + regionCount * 6,
		VM_PRIORITY_SYSTEM);

	X86PagingMethod64Bit* method = X86PagingMethod64Bit::Method();
	VMTranslationMap* map = VMAddressSpace::Kernel()->TranslationMap();
	map->Lock();

	for (uint32 region = 0; region < regionCount; region++) {
		const addr_t regionBase = base + region * kRegionSize;

		vm_page* page = vm_page_allocate_page(&reservation,
			PAGE_STATE_WIRED | VM_PAGE_ALLOC_CLEAR);
		DEBUG_PAGE_ACCESS_END(page);
		const phys_addr_t pageTable
			= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;
		uint64* pageTableEntries = (uint64*)method->KernelPhysicalPageMapper()
			->GetPageTableAt(pageTable);

		for (uint32 i = 0; i < kCPUsPerRegion; i++) {
			const uint32 cpu = region * kCPUsPerRegion + i;
			if (cpu >= cpuCount)
				break;

			page = vm_page_allocate_page(&reservation,
				PAGE_STATE_WIRED | VM_PAGE_ALLOC_CLEAR);
			DEBUG_PAGE_ACCESS_END(page);
			const phys_addr_t stack
				= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;

			for (size_t window = 0; window < 512 / kCPUsPerRegion; window++) {
				uint64* entry = &pageTableEntries[window * kCPUsPerRegion + i];
				X86PagingMethod64Bit::PutPageTableEntryInTable(entry, stack,
					B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, true);
			}

			gCPU[cpu].arch.espfix_stack = regionBase + i * B_PAGE_SIZE
				+ kFrameOffset;
		}

		// The address range was free, but may have been used before: an
		// entry that is replaced may still be cached, see below.
		for (addr_t address = regionBase;
				address < regionBase + kRegionSize; address += 512 * B_PAGE_SIZE) {
			int32 mapCount = 0;
			uint64* entry = X86PagingMethod64Bit::PageDirectoryEntryForAddress(
				method->KernelVirtualPMLTop(), address, true, true,
				&reservation, method->KernelPhysicalPageMapper(), mapCount);
			X86PagingMethod64Bit::SetTableEntry(entry,
				(pageTable & X86_64_PDE_ADDRESS_MASK) | X86_64_PDE_PRESENT
					| X86_64_PDE_WRITABLE);
		}
	}

	map->Unlock();
	vm_page_unreserve_pages(&reservation);

	call_all_cpus_sync(&invalidate_tlb, NULL);
}
