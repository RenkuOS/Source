/*
 * Copyright 2026, Bryan Irvine
 * All rights reserved. Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */
#ifndef _USB_DMA_H
#define _USB_DMA_H


#include <KernelExport.h>
#include <vm/vm.h>


/*!	Some platforms (the Raspberry Pi 4 for one) have USB controllers that do
	not snoop the CPU caches. Memory shared with the controller is therefore
	mapped uncached (normal, non-cacheable) there. Any lines still in the cache
	from the cacheable mapping are written back and dropped first.
*/
static inline void
usb_prepare_dma_area(area_id area, void* address, size_t size)
{
#ifdef __aarch64__
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	size_t line = 4 << ((ctr >> 16) & 0xf);
	for (addr_t p = (addr_t)address; p < (addr_t)address + size; p += line)
		asm volatile("dc civac, %0" : : "r"(p) : "memory");
	asm volatile("dsb sy" : : : "memory");

	physical_entry entry;
	if (get_memory_map(address, B_PAGE_SIZE, &entry, 1) == B_OK) {
		vm_set_area_memory_type(area, entry.address,
			B_WRITE_COMBINING_MEMORY);
	}
#elif defined(__arm__)
	// The same on 32-bit ARM, where the USB controllers of a Tegra 2 do not
	// snoop the caches either: the descriptors the CPU wrote could stay in
	// its cache while the controller read old ones from memory, and the CPU
	// read back a status the controller had already changed. Making the
	// memory non-cacheable writes the cached lines back first.
	(void)size;
	physical_entry entry;
	if (get_memory_map(address, B_PAGE_SIZE, &entry, 1) == B_OK) {
		vm_set_area_memory_type(area, entry.address,
			B_WRITE_COMBINING_MEMORY);
	}
#endif
}


/*!	Creates a physically contiguous kernel area for memory shared with a
	controller. With \a highAddress 0, the memory lies below 4 GiB, as the USB
	stack always required. Otherwise it lies entirely below \a highAddress
	(exclusive), for controllers that can reach less (from the platform's
	DMA window).
*/
static inline area_id
usb_create_dma_area(const char* name, void** address, size_t size,
	phys_addr_t highAddress)
{
	if (highAddress == 0) {
		return create_area(name, address, B_ANY_KERNEL_ADDRESS, size,
			B_32_BIT_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	}

	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = highAddress;
	return create_area_etc(B_SYSTEM_TEAM, name, size, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &virtualRestrictions,
		&physicalRestrictions, address);
}


#endif // _USB_DMA_H
