/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef VRAM_ALLOCATOR_H
#define VRAM_ALLOCATOR_H


#ifdef __HAIKU__
#	include <SupportDefs.h>
#else
// Host build (unit test on Linux): the few Haiku types and codes we use.
#	include <stdint.h>
typedef int32_t status_t;
typedef uint32_t uint32;
typedef uint64_t uint64;
#	ifndef B_OK
#		define B_OK			0
#		define B_NO_MEMORY	((status_t)0x80000000)
#		define B_BAD_VALUE	((status_t)0x80000005)
#		define B_NO_INIT	((status_t)0x8000000d)
#	endif
#endif


// Allocator for a contiguous range of graphics memory, in 4 KB pages.
// Runs are found first-fit, honouring a power-of-two alignment of the
// absolute offset. Two bitmaps: one marks used pages, the other marks the
// first page of every allocation, so that Free() can verify it is given
// exactly an earlier allocation (and catches double frees).
// Not thread-safe: the caller locks.
class VramAllocator {
public:
	static const uint64		kPageSize = 4096;

							VramAllocator();
							~VramAllocator();

			status_t		Init(uint64 base, uint64 size);

			status_t		Allocate(uint64 size, uint64 alignment,
								uint64& offset);
			status_t		Free(uint64 offset, uint64 size);

			uint64			FreeBytes() const
								{ return fFreePages * kPageSize; }
			uint64			LargestFree() const;
			uint64			Size() const
								{ return fPageCount * kPageSize; }

private:
			void			_Uninit();
			bool			_AlignedPage(uint64 page, uint64 alignment,
								uint64& alignedPage) const;

	static	uint64			_FindSet(const uint32* map, uint64 from,
								uint64 to);
	static	uint64			_FindClear(const uint32* map, uint64 from,
								uint64 to);
	static	void			_SetRange(uint32* map, uint64 from, uint64 to,
								bool value);

	static	bool			_Test(const uint32* map, uint64 page)
								{ return (map[page / 32]
									& (1u << (page % 32))) != 0; }

private:
			uint64			fBase;
			uint64			fPageCount;
			uint64			fFreePages;
			uint32*			fUsed;
				// bit set: page is allocated
			uint32*			fStart;
				// bit set: page is the first page of an allocation
};


#endif	// VRAM_ALLOCATOR_H
