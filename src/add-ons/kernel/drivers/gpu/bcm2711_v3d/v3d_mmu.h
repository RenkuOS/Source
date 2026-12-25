/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_MMU_H
#define V3D_MMU_H


/*!	The V3D MMU's page table and the GPU address space, as plain
	computations: no hardware access, no locking. Header only, so that the
	host test (src/tests/add-ons/kernel/drivers/bcm2711_v3d) runs the same
	code.

	The GPU address space is 4 GiB of 4 KiB pages. The page table is a flat
	array of one 32-bit entry per page; page 0 is never mapped, so a null
	GPU address faults.
*/


#include "v3d_registers.h"


static const uint32 kV3dPageShift = 12;
static const uint32 kV3dPageSize = 1 << kV3dPageShift;
static const uint32 kV3dPageCount = 1u << 20;

/*!	The physical memory the MMU sends faulting accesses to (its fault
	redirect register holds only the first page). How many bits of the
	faulting address the redirect keeps is not documented; as a precaution
	the area is 2 MiB, aligned to its size, rather than one page (spec
	1.4).
*/
static const uint32 kV3dScratchSize = 2u << 20;


/*!	The entry that maps a page to \a physical, or 0 if the address is not
	page aligned or beyond the MMU's \a physicalWidth bits (and what an
	entry can hold, 40 bits).
*/
static inline uint32
v3d_page_entry(uint64 physical, uint32 physicalWidth)
{
	if ((physical & (kV3dPageSize - 1)) != 0
		|| (physical >> kV3dPageShift) > kPtePageMask
		|| (physicalWidth < 64 && (physical >> physicalWidth) != 0)) {
		return 0;
	}
	return (uint32)(physical >> kV3dPageShift) | kPteValid | kPteWriteable;
}


/*!	Maps \a size bytes of physically contiguous memory at \a physical to the
	pages from \a page on. \a size is a multiple of the page size. Returns
	the page after the last one written, or 0 if an entry could not be
	built or the range does not fit (nothing is written then).
*/
static inline uint32
v3d_map_run(uint32* table, uint32 page, uint64 physical, uint64 size,
	uint32 physicalWidth)
{
	uint64 count = size >> kV3dPageShift;
	if (page == 0 || page > kV3dPageCount || count > kV3dPageCount - page
		|| v3d_page_entry(physical, physicalWidth) == 0
		|| v3d_page_entry(physical + size - kV3dPageSize, physicalWidth)
			== 0) {
		return 0;
	}

	for (uint64 i = 0; i < count; i++) {
		table[page + i] = v3d_page_entry(physical + (i << kV3dPageShift),
			physicalWidth);
	}
	return page + (uint32)count;
}


static inline void
v3d_unmap_pages(uint32* table, uint32 page, uint32 count)
{
	for (uint32 i = 0; i < count; i++)
		table[page + i] = 0;
}


/*!	First fit for \a count pages in the GPU address space. \a Range is any
	type with "next", "page" and "pageCount" members; \a head is the list of
	ranges in use, sorted by first page. Returns the first page, and in
	\a _link where a new range goes in the list; 0 if there is no room.
*/
template<typename Range>
static uint32
v3d_find_free_pages(Range** head, uint32 count, Range**& _link)
{
	if (count == 0 || count >= kV3dPageCount)
		return 0;

	uint32 page = 1;
	Range** link = head;
	while (*link != NULL && (*link)->page - page < count) {
		page = (*link)->page + (*link)->pageCount;
		link = &(*link)->next;
	}
	if (page > kV3dPageCount - count)
		return 0;

	_link = link;
	return page;
}


/*!	The GPU address of an MMU fault: the fault address register holds its
	upper 32 bits of a \a virtualWidth bit address.
*/
static inline uint64
v3d_fault_address(uint32 faultAddress, uint32 virtualWidth)
{
	if (virtualWidth < 32)
		virtualWidth = 32;
	return (uint64)faultAddress << (virtualWidth - 32);
}


/*!	The name of the unit whose access faulted, from the fault client
	register (Mesa's simulator decodes it the same way).
*/
static inline const char*
v3d_fault_client(uint32 faultClient)
{
	static const char* const kClients[] = {
		"L2T", "PTB", "PSE", "TLB", "CLE", "TFU", "MMU", "GMP"
	};
	uint32 index = faultClient >> 5;
	return index < sizeof(kClients) / sizeof(kClients[0])
		? kClients[index] : "?";
}


#endif	// V3D_MMU_H
