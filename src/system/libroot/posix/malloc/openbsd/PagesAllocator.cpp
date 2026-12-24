/*
 * Copyright 2025, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Augustin Cavalier <waddlesplash>
 */

#include "PagesAllocator.h"

#include <cstdio>
#include <cstring>
#include <errno.h>
#include <new>
#include <sys/mman.h>

#include <locks.h>
#include <syscalls.h>
#include <tls.h>
#include <util/SplayTree.h>


/*! The local page size. Must be a multiple of the system page size. */
static const size_t kPageSize = B_PAGE_SIZE;

/*! The "largest useful" chunk size: any allocations larger than this
 * will get their own area, rather than sharing the common one(s). */
static const size_t kLargestUsefulChunk = 512 * kPageSize;

/*! Amount of virtual address space to reserve when creating new areas. */
/* (The Haiku kernel will ignore reservations if there's no other address
 * space left, so using a large value here should not hurt.) */
static const size_t kReserveAddressSpace = 1 * 1024 * 1024 * 1024;

/*! Cache up to this many percentage points of free memory (compared to used.) */
static const size_t kFreePercentage = 25;

/*! Always forbid more free memory than this, even if it's below kFreePercentage. */
static const size_t kFreeMaximum = 128 * 1024 * 1024;

/*! Always allow this much free memory, even if it's above kFreePercentage. */
static const size_t kFreeMinimum = 128 * kPageSize;

/*! When a free chunk encompasses a whole area and is smaller than this, unmap it. */
static const size_t kMinimumFreeAreaSize = 16 * kPageSize;

/*! Size of each area holding free chunk nodes. */
static const size_t kNodeAreaSize = 16 * kPageSize;

/*! Freed ranges of up to kStashMaximum are collected in kStashCount stashes
 * (by thread), and added to the free chunks together, kStashSize ranges or
 * kStashPages pages at a time. */
static const uint32 kStashCount = 8;
static const int32 kStashSize = 64;
static const size_t kStashPages = 64;
static const size_t kStashMaximum = 8 * kPageSize;


namespace {

class PagesAllocator {
	struct FreeChunk;
	struct FreedRange {
		addr_t	address;
		size_t	size;
	};

public:
	PagesAllocator()
	{
		mutex_init(&fLock, "PagesAllocator lock");
		fUsed = fFree = 0;
		fSpareNodes = fUnusedNodes = fUnusedNodesEnd = NULL;
		fLastArea = -1;
		memset(fCachedAreaInfos, 0, sizeof(fCachedAreaInfos));
		for (uint32 i = 0; i < kStashCount; i++) {
			mutex_init(&fStashes[i].lock, "PagesAllocator stash");
			fStashes[i].count = 0;
			fStashes[i].size = 0;
		}
	}

	~PagesAllocator()
	{
	}

	void BeforeFork()
	{
		mutex_lock(&fLock);
		for (uint32 i = 0; i < kStashCount; i++)
			mutex_lock(&fStashes[i].lock);
	}

	void AfterFork(bool parent)
	{
		if (parent) {
			for (uint32 i = 0; i < kStashCount; i++)
				mutex_unlock(&fStashes[i].lock);
			mutex_unlock(&fLock);
		} else {
			if (fLastArea >= 0)
				fLastArea = area_for((void*)(fLastAreaTop - 1));

			mutex_init(&fLock, "PagesAllocator lock");
			for (uint32 i = 0; i < kStashCount; i++)
				mutex_init(&fStashes[i].lock, "PagesAllocator stash");
		}
	}

	status_t AllocatePages(size_t allocate, void*& address, bool& cleared)
	{
		MutexLocker locker(fLock);

		if (allocate > kLargestUsefulChunk) {
			// Create an area just for this allocation.
			locker.Unlock();
			area_id area = create_area("heap large allocation",
				&address, B_ANY_ADDRESS, allocate,
				B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
			if (area >= 0) {
				locker.Lock();
				fUsed += allocate;
				cleared = true;
				_CacheAreaInfo((addr_t)address, allocate);
				return B_OK;
			}
			return area;
		}

		// Try to use memory from the cache, including the stashed ranges.
		FreeChunk* chunk = _FindFree(allocate);
		if (chunk == NULL && _Unstash())
			chunk = _FindFree(allocate);
		if (chunk != NULL) {
			address = (void*)_Use(chunk, allocate);
			cleared = false;
			return B_OK;
		}

		// Not enough memory in the cache. Allocate some more.
		addr_t mapped;
		status_t status = _Map(allocate, mapped);
		if (status != B_OK)
			return status;

		fUsed += allocate;
		address = (void*)mapped;
		cleared = true;
		return B_OK;
	}

	status_t AllocatePagesAt(void* _address, size_t allocate, bool& cleared)
	{
		const addr_t address = (addr_t)_address;
		MutexLocker locker(fLock);

		if (allocate <= kLargestUsefulChunk) {
			FreeChunk* chunk = fChunksByAddressTree.FindClosest(address, false, true);
			if ((chunk == NULL || chunk->NextAddress() <= address) && _Unstash())
				chunk = fChunksByAddressTree.FindClosest(address, false, true);
			if (chunk != NULL && chunk->NextAddress() > address) {
				// The address is in a free chunk.
				size_t remainingAfter = chunk->size - (address - chunk->address);
				if (remainingAfter < allocate) {
					if (chunk->NextAddress() != fLastAreaTop)
						return B_NO_MEMORY;

					size_t add = allocate - remainingAfter;
					status_t status = _ResizeLastArea(add);
					if (status != B_OK)
						return status;

					// Joins the chunk, so this needs no new node.
					chunk = _Insert(chunk->NextAddress(), add);
				}

				// Cut the beginning?
				if (address == chunk->address) {
					_Use(chunk, allocate);
					cleared = false;
					return B_OK;
				}

				// Why would anyone want to allocate such a specific address, anyway?
				debugger("PagesAllocator: middle-chunk allocation not implemented!");
				return B_ERROR;
			}
		}

		if (address == fLastAreaTop) {
			if (allocate > kLargestUsefulChunk)
				return B_NO_MEMORY;

			status_t status = _ResizeLastArea(allocate);
			if (status == B_OK) {
				fUsed += allocate;
				cleared = true;
				return B_OK;
			}
			return status;
		}
		if (address >= (fLastAreaTop - fLastAreaSize) && address < fLastAreaTop) {
			// We didn't find a matching free chunk, so that isn't going to work.
			return EEXIST;
		}

		locker.Unlock();

		// One last try: see if we can resize the area this belongs to.
		area_info info;
		info.area = area_for((void*)(address - 1));
		if (info.area < 0)
			return info.area;

		status_t status = get_area_info(info.area, &info);
		if (status != B_OK)
			return status;

		if (((addr_t)info.address + info.size) != address)
			return B_NO_MEMORY;

		status = resize_area(info.area, info.size + allocate);
		if (status == B_OK) {
			locker.Lock();
			fUsed += allocate;
			cleared = true;
			return B_OK;
		}

		// TODO: We could add a "resize allowing move" feature to resize_area,
		// which would avoid having to memcpy() the data of large allocations.
		return status;
	}

	status_t FreePages(void* address, size_t size)
	{
		if (size > kStashMaximum)
			return _Free(address, size);

		// Small ranges go to the thread's stash. When it is full, its ranges
		// are added to the free chunks at once; the last one through
		// _Free(), which also returns memory to the system if needed.
		FreedRange ranges[kStashSize];
		int32 count = _Stash((addr_t)address, size, ranges);
		if (count == 0)
			return B_OK;

		// In the order they were freed: neighbours freed in a row then extend
		// the preceding chunk instead of merging with the following one.
		int32 inserted = 0;
		{
			MutexLocker locker(fLock);
			while (inserted < count - 1 && _InsertStashed(ranges[inserted]))
				inserted++;
		}

		status_t status = B_OK;
		for (; inserted < count; inserted++)
			status = _Free((void*)ranges[inserted].address, ranges[inserted].size);
		return status;
	}

private:
	status_t _Free(void* _address, size_t size)
	{
		MutexLocker locker(fLock);

		if (size > fUsed)
			debugger("PagesAllocator: request to free more than allocated");
		fUsed -= size;

		FreeChunk* freedChunk = _Insert((addr_t)_address, size);
		if (freedChunk == NULL) {
			// No memory to keep track of the pages: give them back instead.
			locker.Detach();
			return _UnlockingUnmap((addr_t)_address, size);
		}

		if (size > kLargestUsefulChunk) {
			// TODO: This doesn't deal with a free of a smaller number of pages
			// within a "large allocation" area. We should probably free those
			// immediately also, or at least mark them specially in the trees
			// (so they don't get reused for anything but the large allocation.)

			locker.Detach();
			return _UnlockingRemoveAndUnmap(freedChunk, false);
		}

		if (!_InLastArea(freedChunk->address) && freedChunk->size < kMinimumFreeAreaSize) {
			// If this chunk covers a whole area, or is at the head or tail of one
			// that's smaller than kMinimumFreeAreaSize, we unmap it immediately.
			addr_t areaAddress = 0;
			size_t areaSize = 0;
			_GetAreaInfoFor((void*)freedChunk->address, &areaAddress, &areaSize);
			if (areaSize == size || (areaSize < kMinimumFreeAreaSize
					&& (areaAddress == freedChunk->address
						|| (areaAddress + areaSize) == freedChunk->NextAddress()))) {
				locker.Detach();
				return _UnlockingRemoveAndUnmap(freedChunk, false);
			}
		}

		if (fFree <= _FreeLimit()) {
			// TODO: If not decommitting/unmapping, we might free the pages
			// using MADV_FREE (perhaps on medium-sized chunks with others
			// of equal sizes already present in the tree, at least.)
			return B_OK;
		}

		while (fFree > _FreeLimit()) {
			FreeChunk* chunk = fChunksBySizeTree.FindMax();

			// Try to avoid unmapping the just-freed chunk, or any in the last area
			// besides the topmost.
			while (chunk == freedChunk || _InLastArea(chunk->address)) {
				if (chunk->NextAddress() == fLastAreaTop)
					break;

				FreeChunk* previousChunk = fChunksBySizeTree.PreviousDontSplay(chunk);
				if (previousChunk == NULL) {
					// Just free the maximum-size chunk, whatever it was.
					chunk = fChunksBySizeTree.FindMax();
					break;
				}
				chunk = previousChunk;
			}

			status_t status = _UnlockingRemoveAndUnmap(chunk);
			if (status != B_OK)
				return status;
		}

		return B_OK;
	}

private:
	addr_t _Use(FreeChunk* chunk, size_t amount)
	{
		const addr_t address = chunk->address;
		fChunksBySizeTree.Remove(chunk);

		if (chunk->size == amount) {
			// The whole chunk will be used.
			fChunksByAddressTree.Remove(chunk);
			_FreeNode(chunk);
		} else {
			// Some will be left over. The remainder keeps its neighbours, so
			// its position in the address tree stays valid.
			chunk->address += amount;
			chunk->size -= amount;
			fChunksBySizeTree.Insert(chunk);
		}

		fUsed += amount;
		fFree -= amount;
		return address;
	}

	/*!	Adds the pages to the free chunks, merging them with their neighbours.
		Returns the chunk that now contains them, or \c NULL (and changes
		nothing) if there is no memory for a new chunk node.
	*/
	FreeChunk* _Insert(addr_t address, size_t size)
	{
		FreeChunk* chunk;

		FreeChunk* preceding = fChunksByAddressTree.FindClosest(address, false, false);
		if (preceding != NULL && preceding->NextAddress() == address) {
			fChunksBySizeTree.Remove(preceding);
			chunk = preceding;
			chunk->size += size;
		} else {
			chunk = _AllocateNode();
			if (chunk == NULL)
				return NULL;
			chunk->address = address;
			chunk->size = size;
			fChunksByAddressTree.Insert(chunk);
		}
		fFree += size;

		FreeChunk* following = chunk->address_tree_list_link;
		if (following != NULL && chunk->NextAddress() == following->address) {
			fChunksBySizeTree.Remove(following);
			fChunksByAddressTree.Remove(following);
			chunk->size += following->size;
			_FreeNode(following);
		}
		fChunksBySizeTree.Insert(chunk);

		return chunk;
	}

	FreeChunk* _FindFree(size_t size)
	{
		if (fFree < size)
			return NULL;
		return fChunksBySizeTree.FindClosest(size, true, true);
	}

	/*!	Puts the range into the calling thread's stash. If that was full, its
		ranges are moved to \a ranges first, and their count is returned.
	*/
	int32 _Stash(addr_t address, size_t size, FreedRange* ranges)
	{
		const uint32 index = (uint32)(addr_t)tls_get(TLS_MALLOC_SLOT) % kStashCount;
		PageStash& stash = fStashes[index];
		MutexLocker locker(stash.lock);

		int32 count = 0;
		if (stash.count == kStashSize || stash.size + size > kStashPages * kPageSize) {
			count = stash.count;
			memcpy(ranges, stash.ranges, count * sizeof(FreedRange));
			stash.count = 0;
			stash.size = 0;
		}
		stash.ranges[stash.count].address = address;
		stash.ranges[stash.count++].size = size;
		stash.size += size;
		return count;
	}

	bool _InsertStashed(const FreedRange& range)
	{
		if (_Insert(range.address, range.size) == NULL)
			return false;
		fUsed -= range.size;
		return true;
	}

	/*!	Adds all stashed ranges to the free chunks. Returns whether there were
		any. fLock must be held.
	*/
	bool _Unstash()
	{
		bool unstashed = false;
		for (uint32 i = 0; i < kStashCount; i++) {
			PageStash& stash = fStashes[i];
			MutexLocker locker(stash.lock);
			int32 inserted = 0;
			while (inserted < stash.count && _InsertStashed(stash.ranges[inserted]))
				stash.size -= stash.ranges[inserted++].size;
			if (inserted == 0)
				continue;
			stash.count -= inserted;
			memmove(stash.ranges, stash.ranges + inserted,
				stash.count * sizeof(FreedRange));
			unstashed = true;
		}
		return unstashed;
	}

	/*!	Free chunk nodes live in areas of their own, not in the free pages
		they describe, so that freeing pages never touches (and faults in)
		them. Node areas are never deleted.
	*/
	FreeChunk* _AllocateNode()
	{
		FreeChunk* node = fSpareNodes;
		if (node != NULL) {
			fSpareNodes = node->address_tree_list_link;
			return node;
		}

		if (fUnusedNodes == fUnusedNodesEnd) {
			FreeChunk* nodes;
			area_id area = create_area("heap free chunks", (void**)&nodes,
				B_ANY_ADDRESS, kNodeAreaSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
			if (area < 0)
				return NULL;
			fUnusedNodes = nodes;
			fUnusedNodesEnd = nodes + kNodeAreaSize / sizeof(FreeChunk);
		}
		return fUnusedNodes++;
	}

	void _FreeNode(FreeChunk* node)
	{
		node->address_tree_list_link = fSpareNodes;
		fSpareNodes = node;
	}

	size_t _FreeLimit() const
	{
		size_t freeLimit = ((fUsed * kFreePercentage) / 100);
		if (freeLimit < kFreeMinimum)
			freeLimit = kFreeMinimum;
		else if (freeLimit > kFreeMaximum)
			freeLimit = kFreeMaximum;
		else
			freeLimit = (freeLimit + (kPageSize - 1)) & ~(kPageSize - 1);
		return freeLimit;
	}

private:
	status_t _Map(size_t allocate, addr_t& mapped)
	{
		if (fLastArea >= 0) {
			addr_t oldTop = fLastAreaTop;
			status_t status = _ResizeLastArea(allocate);
			if (status == B_OK) {
				mapped = oldTop;
				return B_OK;
			}
		}

		// Create a new area.
		// TODO: We could use an inner lock here to avoid contention.
		addr_t newAreaBase;
		status_t status = _kern_reserve_address_range(&newAreaBase,
			B_RANDOMIZED_ANY_ADDRESS, kReserveAddressSpace);
		size_t newReservation = (status == B_OK) ? kReserveAddressSpace : 0;

		status = create_area("heap area", (void**)&newAreaBase,
			(status == B_OK) ? B_EXACT_ADDRESS : B_RANDOMIZED_ANY_ADDRESS,
			allocate, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (status < B_OK)
			return status;

		if (fLastAreaReservedTop > fLastAreaTop)
			_kern_unreserve_address_range(fLastAreaTop, fLastAreaReservedTop - fLastAreaTop);

		fLastArea = status;
		fLastAreaTop = newAreaBase + allocate;
		fLastAreaSize = allocate;
		fLastAreaReservedTop = newAreaBase + newReservation;

		mapped = newAreaBase;
		return B_OK;
	}

	bool _InLastArea(addr_t address) const
	{
		return (address < fLastAreaTop
			&& address >= (fLastAreaTop - fLastAreaSize));
	}

	status_t _ResizeLastArea(size_t amount)
	{
		// TODO: We could use an inner lock here to avoid contention.
		status_t status = resize_area(fLastArea, fLastAreaSize + amount);
		if (status == B_OK) {
			fLastAreaTop += amount;
			fLastAreaSize += amount;
		}
		return status;
	}

	status_t _UnlockingRemoveAndUnmap(FreeChunk* chunk, bool relock = true)
	{
		const addr_t address = chunk->address;
		const size_t size = chunk->size;
		fChunksByAddressTree.Remove(chunk);
		fChunksBySizeTree.Remove(chunk);
		fFree -= size;
		_FreeNode(chunk);

		status_t status = _UnlockingUnmap(address, size);
		if (relock)
			mutex_lock(&fLock);
		if (status != B_OK) {
			if (!relock)
				mutex_lock(&fLock);

			// Unmap failed; reinsert the pages. (If there is no node for
			// them either, they are lost.)
			_Insert(address, size);

			if (!relock)
				mutex_unlock(&fLock);
		}
		return status;
	}

	status_t _UnlockingUnmap(addr_t address, size_t size)
	{
		// TODO: We could use an inner lock here to avoid contention.
		MutexLocker locker(fLock, true);

		const addr_t top = address + size;

		const addr_t lastAreaBase = (fLastAreaTop - fLastAreaSize);
		if (address <= lastAreaBase && top >= fLastAreaTop) {
			// The whole area is being deleted.
			const addr_t lastTop = fLastAreaTop, reservedTop = fLastAreaReservedTop;
			fLastArea = -1;
			fLastAreaTop = fLastAreaSize = fLastAreaReservedTop = 0;
			locker.Unlock();

			if (reservedTop > lastTop)
				_kern_unreserve_address_range(lastTop, reservedTop - lastTop);
		} else if (top == fLastAreaTop) {
			// Shrink the top.
			status_t status = resize_area(fLastArea, fLastAreaSize - size);
			if (status != B_OK)
				return status;

			fLastAreaSize -= size;
			fLastAreaTop -= size;
			return B_OK;
		} else if (address == lastAreaBase) {
			// Shrink the bottom.
			if (munmap((void*)address, size) != 0)
				return errno;
			fLastAreaSize -= size;
			return B_OK;
		} else if (address >= lastAreaBase && address < fLastAreaTop) {
			// Cut the middle and get the new ID.
			if (munmap((void*)address, size) != 0)
				return errno;

			fLastAreaSize = fLastAreaTop - top;
			fLastArea = area_for((void*)(fLastAreaTop - 1));
			return B_OK;
		} else {
			// Not in the last area.
			for (size_t i = 0; i < B_COUNT_OF(fCachedAreaInfos); i++) {
				if (address >= fCachedAreaInfos[i].base && address < fCachedAreaInfos[i].top) {
					fCachedAreaInfos[i].base = fCachedAreaInfos[i].top = 0;
					break;
				}
			}
			locker.Unlock();
		}

		if (munmap((void*)address, size) != 0)
			return errno;
		return B_OK;
	}

private:
	void _GetAreaInfoFor(void* address, addr_t* areaBase, size_t* areaSize)
	{
		if (_InLastArea((addr_t)address))
			debugger(NULL);

		for (size_t i = 0; i < B_COUNT_OF(fCachedAreaInfos); i++) {
			if ((addr_t)address < fCachedAreaInfos[i].base
					|| (addr_t)address >= fCachedAreaInfos[i].top)
				continue;

			*areaBase = fCachedAreaInfos[i].base;
			*areaSize = fCachedAreaInfos[i].top - fCachedAreaInfos[i].base;

			if (i != 0) {
				// Move to the front of the cache.
				memmove(&fCachedAreaInfos[1], &fCachedAreaInfos[0],
					sizeof(CachedAreaInfo) * i);
				fCachedAreaInfos[0].base = *areaBase;
				fCachedAreaInfos[0].top = *areaBase + *areaSize;
			}
			return;
		}

		// Not in the cache. Fetch and store it.
		area_info info = {};
		status_t status = get_area_info(area_for(address), &info);
		if (status != B_OK)
			debugger(NULL);

		*areaBase = (addr_t)info.address;
		*areaSize = info.size;
		_CacheAreaInfo((addr_t)info.address, info.size);
	}

	void _CacheAreaInfo(addr_t areaBase, size_t areaSize)
	{
		memmove(&fCachedAreaInfos[1], &fCachedAreaInfos[0],
			sizeof(fCachedAreaInfos) - sizeof(fCachedAreaInfos[0]));

		fCachedAreaInfos[0].base = areaBase;
		fCachedAreaInfos[0].top = areaBase + areaSize;
	}

private:
	struct FreeChunk {
		SplayTreeLink<FreeChunk> address_tree_link;
		SplayTreeLink<FreeChunk> size_tree_link;
		FreeChunk* address_tree_list_link;
			// also links the spare nodes
		FreeChunk* size_tree_list_link;

		addr_t address;
		size_t size;

	public:
		inline addr_t NextAddress() const { return (address + size); }
	};

	struct ChunksByAddressTreeDefinition {
		typedef addr_t		KeyType;
		typedef FreeChunk	NodeType;

		static addr_t GetKey(const FreeChunk* node)
		{
			return node->address;
		}

		static SplayTreeLink<FreeChunk>* GetLink(FreeChunk* node)
		{
			return &node->address_tree_link;
		}

		static int Compare(const addr_t& key, const FreeChunk* node)
		{
			if (key == node->address)
				return 0;
			return (key < node->address) ? -1 : 1;
		}

		static FreeChunk** GetListLink(FreeChunk* node)
		{
			return &node->address_tree_list_link;
		}
	};
	typedef IteratableSplayTree<ChunksByAddressTreeDefinition> ChunksByAddressTree;

	struct ChunksBySizeTreeDefinition {
		struct KeyType {
			size_t size;
			addr_t address;

		public:
			KeyType(size_t _size) : size(_size), address(0) {}
			KeyType(const FreeChunk* chunk) : size(chunk->size), address(chunk->address) {}
		};
		typedef FreeChunk	NodeType;

		static KeyType GetKey(const FreeChunk* node)
		{
			return KeyType(node);
		}

		static SplayTreeLink<FreeChunk>* GetLink(FreeChunk* node)
		{
			return &node->size_tree_link;
		}

		static int Compare(const KeyType& key, const FreeChunk* node)
		{
			if (key.size == node->size)
				return ChunksByAddressTreeDefinition::Compare(key.address, node);
			return (key.size < node->size) ? -1 : 1;
		}

		static FreeChunk** GetListLink(FreeChunk* node)
		{
			return &node->size_tree_list_link;
		}
	};
	typedef IteratableSplayTree<ChunksBySizeTreeDefinition> ChunksBySizeTree;

private:
	mutex	fLock;

	size_t	fUsed;
	size_t	fFree;

	ChunksByAddressTree	fChunksByAddressTree;
	ChunksBySizeTree	fChunksBySizeTree;

	FreeChunk*	fSpareNodes;
	FreeChunk*	fUnusedNodes;
	FreeChunk*	fUnusedNodesEnd;

	area_id		fLastArea;
	addr_t		fLastAreaTop;
	size_t		fLastAreaSize;
	size_t		fLastAreaReservedTop;

	struct CachedAreaInfo {
		addr_t base;
		addr_t top;
	} fCachedAreaInfos[8];

	// Locking order: fLock, then a stash's lock.
	struct PageStash {
		mutex		lock;
		int32		count;
		size_t		size;
		FreedRange	ranges[kStashSize];
	} __attribute__((aligned(128))) fStashes[kStashCount];
		// One stash per cache line (see the heap mutexes in wrapper.c).
};

} // namespace


static char sPagesAllocatorStorage[sizeof(PagesAllocator)]
#if defined(__GNUC__) && __GNUC__ >= 4
	__attribute__((__aligned__(alignof(PagesAllocator))))
#endif
	;
static PagesAllocator* sPagesAllocator;


void
__init_pages_allocator()
{
	sPagesAllocator = new(sPagesAllocatorStorage) PagesAllocator;
}


void
__pages_allocator_before_fork()
{
	sPagesAllocator->BeforeFork();
}


void
__pages_allocator_after_fork(int parent)
{
	sPagesAllocator->AfterFork(parent);
}


status_t
__allocate_pages(void** address, size_t length, int flags, uint8* cleared)
{
	if ((length % kPageSize) != 0)
		debugger("PagesAllocator: incorrectly sized allocate");

	if ((flags & MAP_FIXED) != 0)
		return sPagesAllocator->AllocatePagesAt(*address, length, *(bool*)cleared);

	//fprintf(stderr, "AllocatePages! 0x%x\n", (int)length);
	return sPagesAllocator->AllocatePages(length, *address, *(bool*)cleared);
}


status_t
__free_pages(void* address, size_t length)
{
	if ((length % kPageSize) != 0)
		debugger("PagesAllocator: incorrectly sized free");

	//fprintf(stderr, "FreePages! %p, 0x%x\n", address, (int)length);
	sPagesAllocator->FreePages(address, length);

	// Errors returned from FreePages() indicate problems unmapping memory;
	// in case of failure the pages will always be added to the free lists.
	// So we never tell callers about failures here.
	return B_OK;
}
