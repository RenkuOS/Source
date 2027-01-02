/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_VM_VM_AREA_PAGE_PROTECTIONS_H
#define _KERNEL_VM_VM_AREA_PAGE_PROTECTIONS_H


#include <SupportDefs.h>

#include <vm/vm_types.h>


/*!	The per-page user protections (B_READ_AREA, B_WRITE_AREA and
	B_EXECUTE_AREA) of an area, 4 bits per page.

	The pages are grouped into chunks of kChunkPages pages, aligned relative to an origin
	address that never changes (the area base at the time the protections were created),
	so that the protections never have to be shifted when the area is resized or cut. Only
	chunks with pages whose protection was changed are allocated, all other pages have the
	default protection. This keeps the size of the protections proportional to the parts
	of the area that were actually changed, rather than to the size of the area, which
	matters for large reservations.

	Chunks at the edges of the area may contain stale entries for pages
	outside of the area; Set() must be used for pages that become part of
	the area again.

	All addresses and sizes must be page aligned. The caller is responsible for locking:
	writes require the address space lock, and Set() also requires the area's cache lock.
	Allocation, PrepareSet() and Trim() only need the address space lock. Readers such as
	page faults hold the address space lock.
*/
class VMAreaPageProtections {
public:
	static	VMAreaPageProtections* Create(addr_t origin,
									uint8 defaultProtection,
									uint32 allocationFlags);
	static	void				Delete(VMAreaPageProtections* protections,
									uint32 allocationFlags);

			uint8				Get(addr_t address) const;

			status_t			PrepareSet(addr_t address, size_t size,
									uint8 protection, uint32 allocationFlags);
			void				Set(addr_t address, size_t size,
									uint8 protection);
									// PrepareSet() must have succeeded for
									// the range before

			bool				AnyPageHas(addr_t address, size_t size,
									uint8 protectionMask) const;
			size_t				CountPages(addr_t address, size_t size,
									uint8 protectionMask) const;

			void				Trim(addr_t address, size_t size,
									uint32 allocationFlags);

			status_t			PrepareSplit(addr_t secondAddress,
									size_t secondSize,
									VMAreaPageProtections** _second,
									uint32 allocationFlags) const;
			void				Split(addr_t firstAddress, size_t firstSize,
									addr_t secondAddress, size_t secondSize,
									VMAreaPageProtections* second,
									uint32 allocationFlags);

	static	VMAreaPageProtections* CreateForCopy(size_t chunkCount,
									uint32 allocationFlags);
									// may only be used after CopyFrom()
			size_t				CountChunks() const
									{ return fCount; }
			void				CopyFrom(const VMAreaPageProtections* other,
									uint32 allocationFlags);
									// must have at least as many chunks as
									// the other one, does not allocate memory
			void				Relocate(addr_t oldBase, addr_t newBase);
									// for a copy of the area at another
									// address

private:
	static	const uint32		kChunkShift = 9;
	static	const uint32		kChunkPages = 1 << kChunkShift;

	struct Chunk {
		page_num_t				index;
		uint8					entries[kChunkPages / 2];
	};

								VMAreaPageProtections(addr_t origin,
									uint8 defaultProtection);

	inline	page_num_t			_Page(addr_t address) const;
	inline	page_num_t			_FirstChunk(addr_t address) const;
	inline	page_num_t			_LastChunk(addr_t address, size_t size) const;
			size_t				_LowerBound(page_num_t index) const;
			Chunk*				_AllocateChunk(page_num_t index,
									uint32 allocationFlags) const;
	static	void				_SetEntries(Chunk* chunk, page_num_t firstPage,
									page_num_t lastPage, uint8 protection);

private:
			addr_t				fOrigin;
			uint8				fDefault;
			size_t				fCount;
			Chunk**				fChunks;
				// sorted by index
			Chunk*				fSpare;
				// preallocated by PrepareSplit()
};


#endif	// _KERNEL_VM_VM_AREA_PAGE_PROTECTIONS_H
