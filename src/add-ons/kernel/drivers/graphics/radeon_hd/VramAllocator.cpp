/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "VramAllocator.h"

#include <stdlib.h>
#include <string.h>


static const uint64 kPageShift = 12;


VramAllocator::VramAllocator()
	:
	fBase(0),
	fPageCount(0),
	fFreePages(0),
	fUsed(NULL),
	fStart(NULL)
{
}


VramAllocator::~VramAllocator()
{
	_Uninit();
}


void
VramAllocator::_Uninit()
{
	free(fUsed);
	free(fStart);
	fUsed = NULL;
	fStart = NULL;
	fBase = 0;
	fPageCount = 0;
	fFreePages = 0;
}


status_t
VramAllocator::Init(uint64 base, uint64 size)
{
	_Uninit();

	if (size == 0 || (base % kPageSize) != 0 || (size % kPageSize) != 0
		|| base + size < base) {
		return B_BAD_VALUE;
	}

	uint64 pageCount = size >> kPageShift;
	uint64 words = (pageCount + 31) / 32;
	if (words > (uint64)(size_t)-1 / sizeof(uint32))
		return B_NO_MEMORY;

	fUsed = (uint32*)malloc(words * sizeof(uint32));
	fStart = (uint32*)malloc(words * sizeof(uint32));
	if (fUsed == NULL || fStart == NULL) {
		_Uninit();
		return B_NO_MEMORY;
	}
	memset(fUsed, 0, words * sizeof(uint32));
	memset(fStart, 0, words * sizeof(uint32));

	fBase = base;
	fPageCount = pageCount;
	fFreePages = pageCount;
	return B_OK;
}


status_t
VramAllocator::Allocate(uint64 size, uint64 alignment, uint64& offset)
{
	if (size == 0 || (alignment & (alignment - 1)) != 0)
		return B_BAD_VALUE;
	if (fUsed == NULL)
		return B_NO_INIT;
	if (alignment < kPageSize)
		alignment = kPageSize;
	if (size > fFreePages * kPageSize)
		return B_NO_MEMORY;

	uint64 count = (size + kPageSize - 1) >> kPageShift;

	// First fit. Every page is examined at most a constant number of times:
	// a candidate run is checked up to its first used page, and the next
	// candidate starts beyond that page and the used run it belongs to.
	uint64 candidate;
	if (!_AlignedPage(0, alignment, candidate))
		return B_NO_MEMORY;

	while (candidate <= fPageCount && count <= fPageCount - candidate) {
		uint64 used = _FindSet(fUsed, candidate, candidate + count);
		if (used == candidate + count) {
			_SetRange(fUsed, candidate, candidate + count, true);
			_SetRange(fStart, candidate, candidate + 1, true);
			fFreePages -= count;
			offset = fBase + (candidate << kPageShift);
			return B_OK;
		}

		uint64 next = _FindClear(fUsed, used, fPageCount);
		if (next == fPageCount || !_AlignedPage(next, alignment, candidate))
			break;
	}

	return B_NO_MEMORY;
}


status_t
VramAllocator::Free(uint64 offset, uint64 size)
{
	if (fUsed == NULL)
		return B_NO_INIT;
	if (size == 0 || offset < fBase || (offset % kPageSize) != 0)
		return B_BAD_VALUE;

	uint64 page = (offset - fBase) >> kPageShift;
	if (page >= fPageCount)
		return B_BAD_VALUE;

	uint64 maxSize = (fPageCount - page) << kPageShift;
	if (size > maxSize)
		return B_BAD_VALUE;
	uint64 count = (size + kPageSize - 1) >> kPageShift;
	uint64 end = page + count;

	// The range must be exactly one allocation: it starts one, all its
	// pages are used, no other allocation starts inside it, and the page
	// after it does not continue it.
	if (!_Test(fStart, page)
		|| _FindClear(fUsed, page, end) != end
		|| _FindSet(fStart, page + 1, end) != end
		|| (end < fPageCount && _Test(fUsed, end) && !_Test(fStart, end))) {
		return B_BAD_VALUE;
	}

	_SetRange(fUsed, page, end, false);
	_SetRange(fStart, page, page + 1, false);
	fFreePages += count;
	return B_OK;
}


uint64
VramAllocator::LargestFree() const
{
	uint64 largest = 0;
	uint64 page = 0;
	while (page < fPageCount) {
		uint64 start = _FindClear(fUsed, page, fPageCount);
		if (start == fPageCount)
			break;
		uint64 end = _FindSet(fUsed, start, fPageCount);
		if (end - start > largest)
			largest = end - start;
		page = end;
	}
	return largest * kPageSize;
}


// Returns the first page index >= page whose absolute offset is a multiple
// of alignment. False if that lies beyond the managed range.
bool
VramAllocator::_AlignedPage(uint64 page, uint64 alignment,
	uint64& alignedPage) const
{
	uint64 address = fBase + (page << kPageShift);
	uint64 last = fBase + (fPageCount << kPageShift);
	uint64 mask = alignment - 1;
	if (address > ~(uint64)0 - mask)
		return false;
	uint64 aligned = (address + mask) & ~mask;
	if (aligned >= last)
		return false;
	alignedPage = (aligned - fBase) >> kPageShift;
	return true;
}


// First set bit in [from, to), or to if there is none.
/*static*/ uint64
VramAllocator::_FindSet(const uint32* map, uint64 from, uint64 to)
{
	uint64 bit = from;
	while (bit < to) {
		uint32 word = map[bit / 32] >> (bit % 32);
		if (word != 0) {
			bit += __builtin_ctz(word);
			return bit < to ? bit : to;
		}
		bit = (bit | 31) + 1;
	}
	return to;
}


// First clear bit in [from, to), or to if there is none.
/*static*/ uint64
VramAllocator::_FindClear(const uint32* map, uint64 from, uint64 to)
{
	uint64 bit = from;
	while (bit < to) {
		uint32 shift = bit % 32;
		uint32 word = ~map[bit / 32] >> shift;
		if (word != 0) {
			bit += __builtin_ctz(word);
			return bit < to ? bit : to;
		}
		bit = (bit | 31) + 1;
	}
	return to;
}


/*static*/ void
VramAllocator::_SetRange(uint32* map, uint64 from, uint64 to, bool value)
{
	uint64 bit = from;
	while (bit < to) {
		uint32 shift = bit % 32;
		uint64 bits = 32 - shift;
		if (bits > to - bit)
			bits = to - bit;
		uint32 mask = (bits == 32 ? ~0u : ((1u << bits) - 1)) << shift;
		if (value)
			map[bit / 32] |= mask;
		else
			map[bit / 32] &= ~mask;
		bit += bits;
	}
}
