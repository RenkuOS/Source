/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


#include "VMAreaPageProtections.h"
#include <new>
#include <string.h>
#include <debug.h>
#include <heap.h>
#include <vm/vm.h>


VMAreaPageProtections::VMAreaPageProtections(addr_t origin,
	uint8 defaultProtection)
	:
	fOrigin(origin),
	fDefault(defaultProtection),
	fCount(0),
	fChunks(NULL),
	fSpare(NULL)
{
}


/*static*/ VMAreaPageProtections*
VMAreaPageProtections::Create(addr_t origin, uint8 defaultProtection,
	uint32 allocationFlags)
{
	void* memory = malloc_etc(sizeof(VMAreaPageProtections), allocationFlags);
	if (memory == NULL)
		return NULL;
	return new(memory) VMAreaPageProtections(origin, defaultProtection);
}


/*static*/ void
VMAreaPageProtections::Delete(VMAreaPageProtections* protections,
	uint32 allocationFlags)
{
	if (protections == NULL)
		return;
	for (size_t i = 0; i < protections->fCount; i++)
		free_etc(protections->fChunks[i], allocationFlags);
	free_etc(protections->fChunks, allocationFlags);
	free_etc(protections->fSpare, allocationFlags);
	free_etc(protections, allocationFlags);
}


uint8
VMAreaPageProtections::Get(addr_t address) const
{
	ASSERT((address & (B_PAGE_SIZE - 1)) == 0);
	const page_num_t page = _Page(address);
	const size_t i = _LowerBound(page >> kChunkShift);
	if (i == fCount || fChunks[i]->index != (page >> kChunkShift))
		return fDefault;
	const uint32 entry = page % kChunkPages;
	const uint8 protections = fChunks[i]->entries[entry / 2];
	return (entry % 2 == 0) ? (protections & 0x0f) : (protections >> 4);
}


/*!	Allocates the chunks needed to set the protection of the given range to
	\a protection. Doesn't change any protections.
*/
status_t
VMAreaPageProtections::PrepareSet(addr_t address, size_t size,
	uint8 protection, uint32 allocationFlags)
{
	ASSERT((protection & ~0x0f) == 0);
	if (size == 0 || protection == fDefault)
		return B_OK;
	const page_num_t first = _FirstChunk(address);
	const page_num_t last = _LastChunk(address, size);
	size_t missing = 0;
	size_t i = _LowerBound(first);
	for (page_num_t index = first; index <= last; index++) {
		if (i < fCount && fChunks[i]->index == index)
			i++;
		else
			missing++;
	}
	if (missing == 0)
		return B_OK;
	Chunk** chunks = (Chunk**)malloc_etc((fCount + missing) * sizeof(Chunk*),
		allocationFlags);
	if (chunks == NULL)
		return B_NO_MEMORY;
	// Merge the existing chunks with new ones for the missing indices.
	size_t source = 0, target = 0;
	while (source < fCount && fChunks[source]->index < first)
		chunks[target++] = fChunks[source++];
	for (page_num_t index = first; index <= last; index++) {
		if (source < fCount && fChunks[source]->index == index) {
			chunks[target++] = fChunks[source++];
			continue;
		}
		Chunk* chunk = _AllocateChunk(index, allocationFlags);
		if (chunk == NULL) {
			// Free the chunks allocated so far. The existing ones are in the
			// same order in both arrays.
			for (size_t k = 0, j = 0; k < target; k++) {
				if (j < fCount && chunks[k] == fChunks[j])
					j++;
				else
					free_etc(chunks[k], allocationFlags);
			}
			free_etc(chunks, allocationFlags);
			return B_NO_MEMORY;
		}
		chunks[target++] = chunk;
	}
	while (source < fCount)
		chunks[target++] = fChunks[source++];
	ASSERT(target == fCount + missing);
	free_etc(fChunks, allocationFlags);
	fChunks = chunks;
	fCount = target;
	return B_OK;
}


void
VMAreaPageProtections::Set(addr_t address, size_t size, uint8 protection)
{
	ASSERT((address & (B_PAGE_SIZE - 1)) == 0);
	ASSERT((size & (B_PAGE_SIZE - 1)) == 0);
	ASSERT((protection & ~0x0f) == 0);
	if (size == 0)
		return;
	const page_num_t first = _FirstChunk(address);
	const page_num_t last = _LastChunk(address, size);
	const page_num_t firstPage = _Page(address);
	const page_num_t lastPage = firstPage + size / B_PAGE_SIZE - 1;
	for (size_t i = _LowerBound(first); i < fCount && fChunks[i]->index <= last;
			i++) {
		_SetEntries(fChunks[i], firstPage, lastPage, protection);
	}
	// Pages without a chunk keep the default protection.
	ASSERT(protection == fDefault
		|| _LowerBound(last + 1) - _LowerBound(first) == last - first + 1);
}


/*!	Returns whether any page in the given range has any of the protection
	bits in \a protectionMask.
*/
bool
VMAreaPageProtections::AnyPageHas(addr_t address, size_t size,
	uint8 protectionMask) const
{
	if (size == 0)
		return false;
	const page_num_t first = _FirstChunk(address);
	const page_num_t last = _LastChunk(address, size);
	const size_t start = _LowerBound(first);
	const size_t end = _LowerBound(last + 1);
	if ((fDefault & protectionMask) != 0 && end - start < last - first + 1)
		return true;
	const page_num_t firstPage = _Page(address);
	const page_num_t lastPage = firstPage + size / B_PAGE_SIZE - 1;
	for (size_t i = start; i < end; i++) {
		const Chunk* chunk = fChunks[i];
		page_num_t page = chunk->index << kChunkShift;
		page_num_t chunkLast = page + kChunkPages - 1;
		if (page < firstPage)
			page = firstPage;
		if (chunkLast > lastPage)
			chunkLast = lastPage;
		for (; page <= chunkLast; page++) {
			const uint32 entry = page % kChunkPages;
			uint8 protection = chunk->entries[entry / 2];
			protection = (entry % 2 == 0) ? (protection & 0x0f) : (protection >> 4);
			if ((protection & protectionMask) != 0)
				return true;
		}
	}
	return false;
}


/*!	Returns the number of pages in the given range that have any of the
	protection bits in \a protectionMask.
*/
size_t
VMAreaPageProtections::CountPages(addr_t address, size_t size,
	uint8 protectionMask) const
{
	if (size == 0)
		return 0;
	const page_num_t firstPage = _Page(address);
	const page_num_t lastPage = firstPage + size / B_PAGE_SIZE - 1;
	const size_t end = _LowerBound(_LastChunk(address, size) + 1);
	size_t count = 0, inChunks = 0;
	for (size_t i = _LowerBound(_FirstChunk(address)); i < end; i++) {
		const Chunk* chunk = fChunks[i];
		page_num_t page = chunk->index << kChunkShift;
		page_num_t chunkLast = page + kChunkPages - 1;
		if (page < firstPage)
			page = firstPage;
		if (chunkLast > lastPage)
			chunkLast = lastPage;
		inChunks += chunkLast - page + 1;
		for (; page <= chunkLast; page++) {
			const uint32 entry = page % kChunkPages;
			uint8 protection = chunk->entries[entry / 2];
			protection = (entry % 2 == 0) ? (protection & 0x0f) : (protection >> 4);
			if ((protection & protectionMask) != 0)
				count++;
		}
	}
	if ((fDefault & protectionMask) != 0)
		count += lastPage - firstPage + 1 - inChunks;
	return count;
}


/*!	Frees all chunks that don't intersect with the given range. */
void
VMAreaPageProtections::Trim(addr_t address, size_t size,
	uint32 allocationFlags)
{
	const page_num_t first = _FirstChunk(address);
	const page_num_t last = _LastChunk(address, size);
	size_t target = 0;
	for (size_t i = 0; i < fCount; i++) {
		if (size == 0 || fChunks[i]->index < first || fChunks[i]->index > last)
			free_etc(fChunks[i], allocationFlags);
		else
			fChunks[target++] = fChunks[i];
	}
	fCount = target;
}


/*!	Creates the (empty) protections object for the second part of a split
	area, allocating everything Split() will need for it.
*/
status_t
VMAreaPageProtections::PrepareSplit(addr_t secondAddress, size_t secondSize,
	VMAreaPageProtections** _second, uint32 allocationFlags) const
{
	VMAreaPageProtections* second = Create(fOrigin, fDefault, allocationFlags);
	if (second == NULL)
		return B_NO_MEMORY;

	const page_num_t first = _FirstChunk(secondAddress);
	const page_num_t last = _LastChunk(secondAddress, secondSize);
	const size_t start = _LowerBound(first);
	const size_t count = _LowerBound(last + 1) - start;

	if (count > 0) {
		second->fChunks = (Chunk**)malloc_etc(count * sizeof(Chunk*),
			allocationFlags);

		// The first chunk might be needed by both parts.
		if (second->fChunks != NULL && fChunks[start]->index == first)
			second->fSpare = _AllocateChunk(first, allocationFlags);

		if (second->fChunks == NULL
			|| (fChunks[start]->index == first && second->fSpare == NULL)) {
			Delete(second, allocationFlags);
			return B_NO_MEMORY;
		}
	}

	*_second = second;
	return B_OK;
}


/*!	Moves the protections of the second part of an area that was split into
	\a second, which must have been created by PrepareSplit() with the same
	range, and frees those that are no longer needed by either part.
	This object is left with the protections of the first part.
*/
void
VMAreaPageProtections::Split(addr_t firstAddress, size_t firstSize,
	addr_t secondAddress, size_t secondSize, VMAreaPageProtections* second,
	uint32 allocationFlags)
{
	const page_num_t firstFirst = _FirstChunk(firstAddress);
	const page_num_t firstLast = _LastChunk(firstAddress, firstSize);
	const page_num_t secondFirst = _FirstChunk(secondAddress);
	const page_num_t secondLast = _LastChunk(secondAddress, secondSize);

	ASSERT(second->fCount == 0);

	size_t target = 0;
	for (size_t i = 0; i < fCount; i++) {
		Chunk* chunk = fChunks[i];
		const bool inFirst = firstSize > 0 && chunk->index >= firstFirst
			&& chunk->index <= firstLast;
		const bool inSecond = secondSize > 0 && chunk->index >= secondFirst
			&& chunk->index <= secondLast;

		if (inSecond) {
			if (inFirst) {
				ASSERT(second->fSpare != NULL
					&& second->fSpare->index == chunk->index);
				memcpy(second->fSpare->entries, chunk->entries,
					sizeof(chunk->entries));
				second->fChunks[second->fCount++] = second->fSpare;
				second->fSpare = NULL;
			} else
				second->fChunks[second->fCount++] = chunk;
		}

		if (inFirst)
			fChunks[target++] = chunk;
		else if (!inSecond)
			free_etc(chunk, allocationFlags);
	}
	fCount = target;

	// The spare chunk wasn't needed, if the parts don't share a chunk.
	free_etc(second->fSpare, allocationFlags);
	second->fSpare = NULL;
}


/*static*/ VMAreaPageProtections*
VMAreaPageProtections::CreateForCopy(size_t chunkCount, uint32 allocationFlags)
{
	VMAreaPageProtections* protections = Create(0, 0, allocationFlags);
	if (protections == NULL || chunkCount == 0)
		return protections;

	protections->fChunks = (Chunk**)malloc_etc(chunkCount * sizeof(Chunk*),
		allocationFlags);
	if (protections->fChunks == NULL) {
		Delete(protections, allocationFlags);
		return NULL;
	}

	for (size_t i = 0; i < chunkCount; i++) {
		Chunk* chunk = (Chunk*)malloc_etc(sizeof(Chunk), allocationFlags);
		if (chunk == NULL) {
			Delete(protections, allocationFlags);
			return NULL;
		}
		protections->fChunks[protections->fCount++] = chunk;
	}

	return protections;
}


void
VMAreaPageProtections::CopyFrom(const VMAreaPageProtections* other,
	uint32 allocationFlags)
{
	ASSERT(fCount >= other->fCount);

	fOrigin = other->fOrigin;
	fDefault = other->fDefault;

	for (size_t i = 0; i < other->fCount; i++)
		memcpy(fChunks[i], other->fChunks[i], sizeof(Chunk));

	// Free the chunks that are not needed.
	while (fCount > other->fCount)
		free_etc(fChunks[--fCount], allocationFlags);
}


void
VMAreaPageProtections::Relocate(addr_t oldBase, addr_t newBase)
{
	// Moving the origin along with the area keeps the chunks valid.
	fOrigin = fOrigin - oldBase + newBase;
}


inline page_num_t
VMAreaPageProtections::_Page(addr_t address) const
{
	// The origin is never above the area base, but might have wrapped around
	// when the protections were relocated; the difference is right anyway.
	return (address - fOrigin) / B_PAGE_SIZE;
}


inline page_num_t
VMAreaPageProtections::_FirstChunk(addr_t address) const
{
	return _Page(address) >> kChunkShift;
}


inline page_num_t
VMAreaPageProtections::_LastChunk(addr_t address, size_t size) const
{
	return (_Page(address) + size / B_PAGE_SIZE - 1) >> kChunkShift;
}


/*!	Returns the position of the first chunk with an index >= \a index. */
size_t
VMAreaPageProtections::_LowerBound(page_num_t index) const
{
	size_t lower = 0, upper = fCount;
	while (lower < upper) {
		const size_t middle = (lower + upper) / 2;
		if (fChunks[middle]->index < index)
			lower = middle + 1;
		else
			upper = middle;
	}
	return lower;
}


VMAreaPageProtections::Chunk*
VMAreaPageProtections::_AllocateChunk(page_num_t index,
	uint32 allocationFlags) const
{
	Chunk* chunk = (Chunk*)malloc_etc(sizeof(Chunk), allocationFlags);
	if (chunk == NULL)
		return NULL;

	chunk->index = index;
	memset(chunk->entries, fDefault | (fDefault << 4), sizeof(chunk->entries));
	return chunk;
}


/*static*/ void
VMAreaPageProtections::_SetEntries(Chunk* chunk, page_num_t firstPage,
	page_num_t lastPage, uint8 protection)
{
	page_num_t page = chunk->index << kChunkShift;
	page_num_t chunkLast = page + kChunkPages - 1;
	if (page < firstPage)
		page = firstPage;
	if (chunkLast > lastPage)
		chunkLast = lastPage;

	for (; page <= chunkLast; page++) {
		const uint32 entry = page % kChunkPages;
		uint8& protections = chunk->entries[entry / 2];
		if (entry % 2 == 0)
			protections = (protections & 0xf0) | protection;
		else
			protections = (protections & 0x0f) | (protection << 4);
	}
}
