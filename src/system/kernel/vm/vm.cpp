/*
 * Copyright 2009-2011, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2002-2010, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2001-2002, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <vm/vm.h>

#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include <algorithm>

#include <OS.h>
#include <KernelExport.h>

#include <AutoDeleterDrivers.h>

#include <symbol_versioning.h>

#include <arch/cpu.h>
#include <arch/vm.h>
#include <arch/user_memory.h>
#include <boot/elf.h>
#include <boot/stage2.h>
#include <condition_variable.h>
#include <console.h>
#include <debug.h>
#include <file_cache.h>
#include <fs/fd.h>
#include <heap.h>
#include <kernel.h>
#include <interrupts.h>
#include <lock.h>
#include <low_resource_manager.h>
#include <slab/Slab.h>
#include <smp.h>
#include <system_info.h>
#include <thread.h>
#include <team.h>
#include <tracing.h>
#include <util/AutoLock.h>
#include <util/BitUtils.h>
#include <util/ThreadAutoLock.h>
#include <vm/vm_page.h>
#include <vm/vm_priv.h>
#include <vm/VMAddressSpace.h>
#include <vm/VMArea.h>
#include <vm/VMCache.h>

#include "VMAddressSpaceLocking.h"
#include "VMAnonymousCache.h"
#include "VMAnonymousNoSwapCache.h"
#include "VMAreaPageProtections.h"
#include "IORequest.h"


//#define TRACE_VM
//#define TRACE_FAULTS
#ifdef TRACE_VM
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif
#ifdef TRACE_FAULTS
#	define FTRACE(x) dprintf x
#else
#	define FTRACE(x) ;
#endif


namespace {

class AreaCacheLocking {
public:
	inline bool Lock(VMCache* lockable)
	{
		return false;
	}

	inline void Unlock(VMCache* lockable)
	{
		vm_area_put_locked_cache(lockable);
	}
};

class AreaCacheLocker : public AutoLocker<VMCache, AreaCacheLocking> {
public:
	inline AreaCacheLocker(VMCache* cache = NULL)
		: AutoLocker<VMCache, AreaCacheLocking>(cache, true)
	{
	}

	inline AreaCacheLocker(VMArea* area)
		: AutoLocker<VMCache, AreaCacheLocking>()
	{
		SetTo(area);
	}

	inline void SetTo(VMCache* cache, bool alreadyLocked)
	{
		AutoLocker<VMCache, AreaCacheLocking>::SetTo(cache, alreadyLocked);
	}

	inline void SetTo(VMArea* area)
	{
		return AutoLocker<VMCache, AreaCacheLocking>::SetTo(
			area != NULL ? vm_area_get_locked_cache(area) : NULL, true, true);
	}
};


class VMCacheChainLocker {
public:
	VMCacheChainLocker()
		:
		fTopCache(NULL),
		fBottomCache(NULL)
	{
	}

	VMCacheChainLocker(VMCache* topCache)
		:
		fTopCache(topCache),
		fBottomCache(topCache)
	{
	}

	~VMCacheChainLocker()
	{
		Unlock();
	}

	void SetTo(VMCache* topCache)
	{
		fTopCache = topCache;
		fBottomCache = topCache;

		if (topCache != NULL)
			topCache->SetUserData(NULL);
	}

	VMCache* LockSourceCache()
	{
		if (fBottomCache == NULL || fBottomCache->source == NULL)
			return NULL;

		VMCache* previousCache = fBottomCache;

		fBottomCache = fBottomCache->source;
		fBottomCache->Lock();
		fBottomCache->AcquireRefLocked();
		fBottomCache->SetUserData(previousCache);

		return fBottomCache;
	}

	void LockAllSourceCaches()
	{
		while (LockSourceCache() != NULL) {
		}
	}

	void Unlock(VMCache* exceptCache = NULL)
	{
		if (fTopCache == NULL)
			return;

		// Unlock caches in source -> consumer direction. This is important to
		// avoid double-locking and a reversal of locking order in case a cache
		// is eligable for merging.
		VMCache* cache = fBottomCache;
		while (cache != NULL) {
			VMCache* nextCache = (VMCache*)cache->UserData();
			if (cache != exceptCache)
				cache->ReleaseRefAndUnlock(cache != fTopCache);

			if (cache == fTopCache)
				break;

			cache = nextCache;
		}

		fTopCache = NULL;
		fBottomCache = NULL;
	}

	void UnlockKeepRefs(bool keepTopCacheLocked)
	{
		if (fTopCache == NULL)
			return;

		VMCache* nextCache = fBottomCache;
		VMCache* cache = NULL;

		while (keepTopCacheLocked
				? nextCache != fTopCache : cache != fTopCache) {
			cache = nextCache;
			nextCache = (VMCache*)cache->UserData();
			cache->Unlock(cache != fTopCache);
		}
	}

	void RelockCaches(bool topCacheLocked)
	{
		if (fTopCache == NULL)
			return;

		VMCache* nextCache = fTopCache;
		VMCache* cache = NULL;
		if (topCacheLocked) {
			cache = nextCache;
			nextCache = cache->source;
		}

		while (cache != fBottomCache && nextCache != NULL) {
			VMCache* consumer = cache;
			cache = nextCache;
			nextCache = cache->source;
			cache->Lock();
			cache->SetUserData(consumer);
		}
	}

private:
	VMCache*	fTopCache;
	VMCache*	fBottomCache;
};

} // namespace


// The memory reserve an allocation of the certain priority must not touch.
static const size_t kMemoryReserveForPriority[] = {
	VM_MEMORY_RESERVE_USER,		// user
	VM_MEMORY_RESERVE_SYSTEM,	// system
	0							// VIP
};


static ObjectCache** sPageMappingsObjectCaches;
static uint32 sPageMappingsMask;

rw_lock gAreaCacheLock = RW_LOCK_INITIALIZER("area->cache");

static rw_spinlock sAvailableMemoryLock = B_RW_SPINLOCK_INITIALIZER;
static int64 sAvailableMemory;
#if ENABLE_SWAP_SUPPORT
static int64 sAvailableMemoryAndSwap;
#endif
static int64 sNeededMemory;

static uint32 sPageFaults;
static int64 sUserFaultTime;
	// microseconds user threads spent in page faults
static int64 sUserFaults;
static VMPhysicalPageMapper* sPhysicalPageMapper;


// function declarations
static void delete_area(VMAddressSpace* addressSpace, VMArea* area,
	bool deletingAddressSpace, bool alreadyRemoved = false);
static status_t check_protection(team_id& team, uint32* protection);


//	#pragma mark -


#if VM_PAGE_FAULT_TRACING

namespace VMPageFaultTracing {

class PageFaultStart : public AbstractTraceEntry {
public:
	PageFaultStart(addr_t address, bool write, bool user, addr_t pc)
		:
		fAddress(address),
		fPC(pc),
		fWrite(write),
		fUser(user)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("page fault %#lx %s %s, pc: %#lx", fAddress,
			fWrite ? "write" : "read", fUser ? "user" : "kernel", fPC);
	}

private:
	addr_t	fAddress;
	addr_t	fPC;
	bool	fWrite;
	bool	fUser;
};


// page fault errors
enum {
	PAGE_FAULT_ERROR_NO_AREA		= 0,
	PAGE_FAULT_ERROR_KERNEL_ONLY,
	PAGE_FAULT_ERROR_WRITE_PROTECTED,
	PAGE_FAULT_ERROR_READ_PROTECTED,
	PAGE_FAULT_ERROR_EXECUTE_PROTECTED,
	PAGE_FAULT_ERROR_KERNEL_BAD_USER_MEMORY,
	PAGE_FAULT_ERROR_NO_ADDRESS_SPACE
};


class PageFaultError : public AbstractTraceEntry {
public:
	PageFaultError(area_id area, status_t error)
		:
		fArea(area),
		fError(error)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		switch (fError) {
			case PAGE_FAULT_ERROR_NO_AREA:
				out.Print("page fault error: no area");
				break;
			case PAGE_FAULT_ERROR_KERNEL_ONLY:
				out.Print("page fault error: area: %ld, kernel only", fArea);
				break;
			case PAGE_FAULT_ERROR_WRITE_PROTECTED:
				out.Print("page fault error: area: %ld, write protected",
					fArea);
				break;
			case PAGE_FAULT_ERROR_READ_PROTECTED:
				out.Print("page fault error: area: %ld, read protected", fArea);
				break;
			case PAGE_FAULT_ERROR_EXECUTE_PROTECTED:
				out.Print("page fault error: area: %ld, execute protected",
					fArea);
				break;
			case PAGE_FAULT_ERROR_KERNEL_BAD_USER_MEMORY:
				out.Print("page fault error: kernel touching bad user memory");
				break;
			case PAGE_FAULT_ERROR_NO_ADDRESS_SPACE:
				out.Print("page fault error: no address space");
				break;
			default:
				out.Print("page fault error: area: %ld, error: %s", fArea,
					strerror(fError));
				break;
		}
	}

private:
	area_id		fArea;
	status_t	fError;
};


class PageFaultDone : public AbstractTraceEntry {
public:
	PageFaultDone(area_id area, VMCache* topCache, VMCache* cache,
			vm_page* page)
		:
		fArea(area),
		fTopCache(topCache),
		fCache(cache),
		fPage(page)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("page fault done: area: %ld, top cache: %p, cache: %p, "
			"page: %p", fArea, fTopCache, fCache, fPage);
	}

private:
	area_id		fArea;
	VMCache*	fTopCache;
	VMCache*	fCache;
	vm_page*	fPage;
};

}	// namespace VMPageFaultTracing

#	define TPF(x) new(std::nothrow) VMPageFaultTracing::x;
#else
#	define TPF(x) ;
#endif	// VM_PAGE_FAULT_TRACING


//	#pragma mark - page mappings allocation


static void
create_page_mappings_object_caches()
{
	// We want an even power of 2 smaller than the number of CPUs.
	const int32 numCPUs = smp_get_num_cpus();
	int32 count = next_power_of_2(numCPUs);
	if (count > numCPUs)
		count >>= 1;
	sPageMappingsMask = count - 1;

	sPageMappingsObjectCaches = new object_cache*[count];
	if (sPageMappingsObjectCaches == NULL)
		panic("failed to allocate page mappings object_cache array");

	for (int32 i = 0; i < count; i++) {
		char name[32];
		snprintf(name, sizeof(name), "page mappings %" B_PRId32, i);

		object_cache* cache = create_object_cache_etc(name,
			sizeof(vm_page_mapping), 0, 0, 64, 128, CACHE_LARGE_SLAB, NULL, NULL,
			NULL, NULL);
		if (cache == NULL)
			panic("failed to create page mappings object_cache");

		object_cache_set_minimum_reserve(cache, 1024);
		sPageMappingsObjectCaches[i] = cache;
	}
}


static object_cache*
page_mapping_object_cache_for(page_num_t page)
{
	return sPageMappingsObjectCaches[page & sPageMappingsMask];
}


static vm_page_mapping*
allocate_page_mapping(page_num_t page, uint32 flags = 0)
{
	return (vm_page_mapping*)object_cache_alloc(page_mapping_object_cache_for(page),
		flags);
}


void
vm_free_page_mapping(page_num_t page, vm_page_mapping* mapping, uint32 flags)
{
	object_cache_free(page_mapping_object_cache_for(page), mapping, flags);
}


//	#pragma mark -


/*!	The page's cache must be locked.
*/
static inline void
increment_page_wired_count(vm_page* page)
{
	if (!page->IsMapped())
		atomic_add(&gMappedPagesCount, 1);
	page->IncrementWiredCount();
}


/*!	The page's cache must be locked.
*/
static inline void
decrement_page_wired_count(vm_page* page)
{
	page->DecrementWiredCount();
	if (!page->IsMapped())
		atomic_add(&gMappedPagesCount, -1);
}


static inline addr_t
virtual_page_address(VMArea* area, vm_page* page)
{
	return area->Base()
		+ ((page->cache_offset << PAGE_SHIFT) - area->cache_offset);
}


static inline bool
is_page_in_area(VMArea* area, vm_page* page)
{
	off_t pageCacheOffsetBytes = (off_t)(page->cache_offset << PAGE_SHIFT);
	return pageCacheOffsetBytes >= area->cache_offset
		&& pageCacheOffsetBytes < area->cache_offset + (off_t)area->Size();
}


//! You need to have the address space locked when calling this function
static VMArea*
lookup_area(VMAddressSpace* addressSpace, area_id id)
{
	VMAreas::ReadLock();

	VMArea* area = VMAreas::LookupLocked(id);
	if (area != NULL && area->address_space != addressSpace)
		area = NULL;

	VMAreas::ReadUnlock();

	return area;
}


static inline uint32
area_page_protections_allocation_flags(VMArea* area)
{
	return area->address_space == VMAddressSpace::Kernel()
		? HEAP_DONT_LOCK_KERNEL_SPACE : 0;
}


static status_t
allocate_area_page_protections(VMArea* area)
{
	// init the page protections for all pages to that of the area
	uint32 areaProtection = area->protection
		& (B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA);
	area->page_protections = VMAreaPageProtections::Create(area->Base(),
		areaProtection, area_page_protections_allocation_flags(area));
	if (area->page_protections == NULL)
		return B_NO_MEMORY;

	// clear protections from the area
	area->protection &= ~(B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA
		| B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_KERNEL_EXECUTE_AREA);
	return B_OK;
}


static inline uint32
get_area_page_protection(VMArea* area, addr_t pageAddress)
{
	if (area->page_protections == NULL)
		return area->protection;

	ASSERT(pageAddress >= area->Base()
		&& pageAddress < area->Base() + area->Size());
	uint32 protection = area->page_protections->Get(pageAddress);

	uint32 kernelProtection = 0;
	if ((protection & B_READ_AREA) != 0)
		kernelProtection |= B_KERNEL_READ_AREA;
	if ((protection & B_WRITE_AREA) != 0)
		kernelProtection |= B_KERNEL_WRITE_AREA;

	// If this is a kernel area we return only the kernel flags.
	if (area->address_space == VMAddressSpace::Kernel())
		return kernelProtection;

	return protection | kernelProtection;
}


static size_t
count_cache_pages_outside_area(VMArea* area)
{
	VMCache* cache = area->cache;
	const page_num_t first = area->cache_offset >> PAGE_SHIFT;
	const page_num_t end = first + area->Size() / B_PAGE_SIZE;
	size_t pages = 0;
	for (VMCachePagesTree::Iterator it = cache->pages.GetIterator();
			vm_page* page = it.Next();) {
		if (page->cache_offset < first || page->cache_offset >= end)
			pages++;
	}

	VMAnonymousCache* anonymous = dynamic_cast<VMAnonymousCache*>(cache);
	if (anonymous != NULL && anonymous->HasSwappedPages()) {
		for (off_t offset = cache->virtual_base; offset < cache->virtual_end;
				offset += B_PAGE_SIZE) {
			const page_num_t index = offset >> PAGE_SHIFT;
			if ((index < first || index >= end)
					&& cache->LookupPage(offset) == NULL
					&& cache->StoreHasPage(offset)) {
				pages++;
			}
		}
	}
	return pages;
}


/*! Computes the committed size an area's cache ought to have,
	based on the area's page_protections and any pages already present.
*/
static inline size_t
compute_area_page_commitment(VMArea* area)
{
	uint32 commitProtection = B_WRITE_AREA | B_KERNEL_WRITE_AREA;
	if (area->cache->source == NULL)
		commitProtection |= B_READ_AREA | B_KERNEL_READ_AREA;

	if (area->page_protections == NULL) {
		if ((area->protection & commitProtection) != 0)
			return area->Size() / B_PAGE_SIZE;

		// No page needs commitment because of its protection, but pages that
		// are present in the cache or its store stay committed.
		VMCache* cache = area->cache;
		const page_num_t firstPage = area->cache_offset >> PAGE_SHIFT;
		const page_num_t pageCount = area->Size() / B_PAGE_SIZE;
		size_t pages = 0;
		for (VMCachePagesTree::Iterator it = cache->pages.GetIterator(firstPage,
				true, true); vm_page* page = it.Next();) {
			if (page->cache_offset >= firstPage + pageCount)
				break;
			pages++;
		}

		// After any page is swapped out, this looks up every page with the
		// cache locked. The linear cost can be high for large reservations.
		VMAnonymousCache* anonymousCache = dynamic_cast<VMAnonymousCache*>(cache);
		const bool storeMightHavePages = anonymousCache != NULL
			? anonymousCache->HasSwappedPages()
			: dynamic_cast<VMAnonymousNoSwapCache*>(cache) == NULL;
		if (storeMightHavePages) {
			for (page_num_t i = 0; i < pageCount; i++) {
				const off_t pageOffset = area->cache_offset + i * B_PAGE_SIZE;
				if (cache->LookupPage(pageOffset) == NULL
					&& cache->StoreHasPage(pageOffset)) {
					pages++;
				}
			}
		}

		return pages;
	}

	// All pages whose protection needs commitment...
	VMAreaPageProtections* protections = area->page_protections;
	const uint8 userCommitProtection
		= commitProtection & (B_READ_AREA | B_WRITE_AREA);
	size_t pages = protections->CountPages(area->Base(), area->Size(),
		userCommitProtection);

	// ... plus all other pages that are present in the cache or its store.
	VMCache* cache = area->cache;
	const page_num_t firstPage = area->cache_offset >> PAGE_SHIFT;
	const page_num_t pageCount = area->Size() / B_PAGE_SIZE;
	for (VMCachePagesTree::Iterator it = cache->pages.GetIterator(firstPage,
			true, true); vm_page* page = it.Next();) {
		if (page->cache_offset >= firstPage + pageCount)
			break;

		const addr_t address
			= area->Base() + (page->cache_offset - firstPage) * B_PAGE_SIZE;
		ASSERT(address >= area->Base()
			&& address < area->Base() + area->Size());
		if ((protections->Get(address) & userCommitProtection) == 0)
			pages++;
	}

	// If any page is swapped out, every page is looked up with the cache
	// locked; the linear cost can be high for large reservations. (Pages are
	// only removed from the cache with the cache locked, after being stored.)
	VMAnonymousCache* anonymousCache = dynamic_cast<VMAnonymousCache*>(cache);
	const bool storeMightHavePages = anonymousCache != NULL
		? anonymousCache->HasSwappedPages()
		: dynamic_cast<VMAnonymousNoSwapCache*>(cache) == NULL;
	if (storeMightHavePages) {
		for (page_num_t i = 0; i < pageCount; i++) {
			const off_t pageOffset = area->cache_offset + i * B_PAGE_SIZE;
			if ((protections->Get(area->Base() + i * B_PAGE_SIZE)
					& userCommitProtection) == 0
				&& cache->LookupPage(pageOffset) == NULL
				&& cache->StoreHasPage(pageOffset)) {
				pages++;
			}
		}
	}

	return pages;
}


static bool
is_area_only_cache_user(VMArea* area)
{
	return area->cache->type == CACHE_TYPE_RAM
		&& area->cache->areas.First() == area
		&& area->cache->areas.GetNext(area) == NULL
		&& area->cache->consumers.IsEmpty();
}


/*!	The caller must have reserved enough pages the translation map
	implementation might need to map this page.
	The page's cache must be locked.
*/
static status_t
map_page(VMArea* area, vm_page* page, addr_t address, uint32 protection,
	vm_page_reservation* reservation)
{
	VMTranslationMap* map = area->address_space->TranslationMap();

	bool wasMapped = page->IsMapped();

	if (area->wiring == B_NO_LOCK) {
		DEBUG_PAGE_ACCESS_CHECK(page);

		bool isKernelSpace = area->address_space == VMAddressSpace::Kernel();
		vm_page_mapping* mapping = allocate_page_mapping(page->physical_page_number,
			CACHE_DONT_WAIT_FOR_MEMORY
				| (isKernelSpace ? CACHE_DONT_LOCK_KERNEL_SPACE : 0));
		if (mapping == NULL)
			return B_NO_MEMORY;

		mapping->page = page;
		mapping->area = area;

		map->Lock();

		map->Map(address, page->physical_page_number * B_PAGE_SIZE, protection,
			area->MemoryType(), reservation);

		// insert mapping into lists
		if (!page->IsMapped())
			atomic_add(&gMappedPagesCount, 1);

		page->mappings.Add(mapping);
		area->mappings.Add(mapping);

		map->Unlock();
	} else {
		DEBUG_PAGE_ACCESS_CHECK(page);

		map->Lock();
		map->Map(address, page->physical_page_number * B_PAGE_SIZE, protection,
			area->MemoryType(), reservation);
		map->Unlock();

		increment_page_wired_count(page);
	}

	if (!wasMapped) {
		// The page is mapped now, so we must not remain in the cached queue.
		// It also makes sense to move it from the inactive to the active, since
		// otherwise the page daemon wouldn't come to keep track of it (in idle
		// mode) -- if the page isn't touched, it will be deactivated after a
		// full iteration through the queue at the latest.
		if (page->State() == PAGE_STATE_CACHED
				|| page->State() == PAGE_STATE_INACTIVE) {
			vm_page_set_state(page, PAGE_STATE_ACTIVE);
		}
	}

	return B_OK;
}


/*!	The caller must hold the lock of the page's cache. */
static inline status_t
unmap_page(VMArea* area, addr_t virtualAddress)
{
	return area->address_space->TranslationMap()->UnmapPage(area,
		virtualAddress, true);
}


/*!	The caller must hold the lock of all mapped pages' caches. */
static inline void
unmap_pages(VMArea* area, addr_t base, size_t size)
{
	area->address_space->TranslationMap()->UnmapPages(area, base, size, true);
}


/*!	Frees the page tables of the range that map nothing anymore, once the
	range was unmapped for good (the area left it). The address space must be
	write-locked.
*/
static inline void
free_unused_paging_structures(VMArea* area, addr_t base, size_t size)
{
	if (size == 0)
		return;

	area->address_space->TranslationMap()->FreeUnusedPagingStructures(base,
		base + (size - 1));
}


static inline bool
intersect_area(VMArea* area, addr_t& address, addr_t& size, addr_t& offset)
{
	if (address < area->Base()) {
		offset = area->Base() - address;
		if (offset >= size)
			return false;

		address = area->Base();
		size -= offset;
		offset = 0;
		if (size > area->Size())
			size = area->Size();

		return true;
	}

	offset = address - area->Base();
	if (offset >= area->Size())
		return false;

	if (size >= area->Size() - offset)
		size = area->Size() - offset;

	return true;
}


/*!	Returns whether the page writer is writing any page of \a cache in the
	given range. The cache must be locked.
*/
static bool
has_pages_being_written(VMCache* cache, off_t offset, off_t size)
{
	const page_num_t endPage = (offset + size + B_PAGE_SIZE - 1) >> PAGE_SHIFT;

	VMCachePagesTree::Iterator it = cache->pages.GetIterator(
		offset >> PAGE_SHIFT, true, true);
	for (vm_page* page = it.Next(); page != NULL && page->cache_offset < endPage;
			page = it.Next()) {
		if (page->busy && page->busy_io)
			return true;
	}

	return false;
}


/*!	Waits until the page writer has finished writing the pages of \a cache in
	the given range. The caller must hold a reference to the cache, but not its
	lock, and should have blocked page writes in it.
*/
static void
wait_for_page_writes(VMCache* cache, off_t offset, off_t size)
{
	const page_num_t startPage = offset >> PAGE_SHIFT;
	const page_num_t endPage = (offset + size + B_PAGE_SIZE - 1) >> PAGE_SHIFT;

	cache->Lock();

	VMCachePagesTree::Iterator it = cache->pages.GetIterator(startPage, true,
		true);
	for (vm_page* page = it.Next(); page != NULL && page->cache_offset < endPage;
			page = it.Next()) {
		if (!page->busy || !page->busy_io)
			continue;

		cache->WaitForPageEvents(page, PAGE_EVENT_NOT_BUSY, true);

		// The pages we passed can't have become busy_io again, but the tree
		// may have changed.
		it = cache->pages.GetIterator(startPage, true, true);
	}

	cache->Unlock();
}


/*!	Undoes BlockPageWrites() and releases the reference that came with it.
	The cache must not be locked.
*/
static void
unblock_page_writes(VMCache* cache)
{
	cache->Lock();
	cache->UnblockPageWrites();
	cache->ReleaseRefAndUnlock();
}


/*!	Moves the page protections of \a secondArea, which was split off \a area,
	from \a area to \a secondProtections (prepared by
	VMAreaPageProtections::PrepareSplit()) and sets them for \a secondArea.
*/
static void
split_area_page_protections(VMArea* area, VMArea* secondArea,
	VMAreaPageProtections* secondProtections, uint32 allocationFlags)
{
	if (secondProtections == NULL)
		return;

	area->page_protections->Split(area->Base(), area->Size(),
		secondArea->Base(), secondArea->Size(), secondProtections,
		allocationFlags);
	secondArea->page_protections = secondProtections;
}


/*!	Cuts a piece out of an area. If the given cut range covers the complete
	area, it is deleted. If it covers the beginning or the end, the area is
	resized accordingly. If the range covers some part in the middle of the
	area, it is split in two; in this case the second area is returned via
	\a _secondArea (the variable is left untouched in the other cases). The
	pages behind the cut stay mapped, and their mappings and wired ranges move
	to the second area.
	The address space must be write locked.
	The caller must ensure that no part of the given range is wired.
	If the function had to unlock the address space to wait, it returns \c B_OK
	without having changed anything, and sets \a _waited to \c true. The
	caller must then start over, as \a area may be gone. \a _blockedCache
	is the cache whose page writes the function blocked to wait (with a
	reference), or \c NULL. The caller keeps it blocked while starting over,
	and unblocks it with unblock_page_writes() when it's done.
*/
static status_t
cut_area(VMAddressSpace* addressSpace, VMArea* area, addr_t address,
	addr_t size, VMArea** _secondArea, bool kernel, bool& _waited,
	VMCache*& _blockedCache)
{
	addr_t offset;
	if (!intersect_area(area, address, size, offset))
		return B_OK;

	// Is the area fully covered?
	if (address == area->Base() && size == area->Size()) {
		delete_area(addressSpace, area, false);
		return B_OK;
	}

	int priority;
	uint32 allocationFlags;
	if (addressSpace == VMAddressSpace::Kernel()) {
		priority = VM_PRIORITY_SYSTEM;
		allocationFlags = HEAP_DONT_WAIT_FOR_MEMORY
			| HEAP_DONT_LOCK_KERNEL_SPACE;
	} else {
		priority = VM_PRIORITY_USER;
		allocationFlags = 0;
	}

	VMCache* cache = vm_area_get_locked_cache(area);
	VMCacheChainLocker cacheChainLocker(cache);
	cacheChainLocker.LockAllSourceCaches();

	// If no one else uses the area's cache and it's an anonymous cache, we can
	// resize or split it, too.
	const bool onlyCacheUser = is_area_only_cache_user(area);

	int resizePriority = priority;
	const bool overcommitting = (area->protection & B_OVERCOMMITTING_AREA) != 0,
		writable = (area->protection & (B_WRITE_AREA | B_KERNEL_WRITE_AREA)) != 0;
	if (onlyCacheUser && !overcommitting && (area->page_protections != NULL || !writable)) {
		// We'll adjust commitments directly, rather than letting VMCache do it.
		resizePriority = -1;
	}

	const addr_t oldSize = area->Size();

	// Cut the end only?
	if (offset > 0 && size == (area->Size() - offset)) {
		status_t error = addressSpace->ResizeArea(area, offset,
			allocationFlags);
		if (error != B_OK)
			return error;

		if (area->page_protections != NULL) {
			area->page_protections->Trim(area->Base(), area->Size(),
				allocationFlags);
		}

		// unmap pages
		unmap_pages(area, address, size);
		free_unused_paging_structures(area, address, size);

		if (onlyCacheUser) {
			// Since VMCache::Resize() can temporarily drop the lock, we must
			// unlock all lower caches to prevent locking order inversion.
			cacheChainLocker.Unlock(cache);
			cacheChainLocker.SetTo(cache);

			// If the cache had other users before, it may have the wrong base.
			status_t status = cache->Rebase(area->cache_offset, resizePriority);
			ASSERT_ALWAYS(status == B_OK);

			status = cache->Resize(area->cache_offset + area->Size(), resizePriority);
			ASSERT_ALWAYS(status == B_OK);
		}

		if (resizePriority == -1) {
			const size_t newCommitmentPages = compute_area_page_commitment(area);
			cache->Commit(newCommitmentPages * B_PAGE_SIZE, priority);
		}

		return B_OK;
	}

	// Cut the beginning only?
	if (area->Base() == address) {
		// resize the area
		status_t error = addressSpace->ShrinkAreaHead(area, area->Size() - size,
			allocationFlags);
		if (error != B_OK)
			return error;

		if (area->page_protections != NULL) {
			area->page_protections->Trim(area->Base(), area->Size(),
				allocationFlags);
		}

		// unmap pages
		unmap_pages(area, address, size);
		free_unused_paging_structures(area, address, size);

		if (onlyCacheUser) {
			// Since VMCache::Rebase() can temporarily drop the lock, we must
			// unlock all lower caches to prevent locking order inversion.
			cacheChainLocker.Unlock(cache);
			cacheChainLocker.SetTo(cache);

			status_t status = cache->Rebase(area->cache_offset + size, resizePriority);
			ASSERT_ALWAYS(status == B_OK);

			// If the cache had other users before, it may be larger than wanted.
			status = cache->Resize(cache->virtual_base + area->Size(), resizePriority);
			ASSERT_ALWAYS(status == B_OK);
		}

		area->cache_offset += size;
		if (resizePriority == -1) {
			const size_t newCommitmentPages = compute_area_page_commitment(area);
			cache->Commit(newCommitmentPages * B_PAGE_SIZE, priority);
		}

		return B_OK;
	}

	// The tough part -- cut a piece out of the middle of the area.
	// We do that by shrinking the area to the begin section and creating a
	// new area for the end section.
	const addr_t firstNewSize = offset;
	const addr_t secondBase = address + size;
	const addr_t secondSize = area->Size() - offset - size;
	const off_t secondCacheOffset = area->cache_offset + (secondBase - area->Base());

	if (onlyCacheUser
		&& has_pages_being_written(cache, secondCacheOffset, secondSize)) {
		// The pages behind the cut move to a new cache below (Adopt()), but a
		// page the page writer is writing must not move: the writer finishes
		// with it in this cache. We must not wait for it with the address
		// space locked, though: the write may only complete after another
		// I/O, whose completion needs this address space's lock (the I/O
		// notifier unlocking the buffer of a read() or write() of this team,
		// for instance). So unlock everything, wait while the page writer
		// starts no new writes in this cache, and let the caller start over;
		// the cache stays blocked until the caller is done.
		// (Pages that a fault is reading in don't move either, but nobody
		// needs to wait for those, see VMCache::Adopt().)
		ASSERT_PRINT(addressSpace->IsWriteLockedOnce(),
			"address space %p must be write locked exactly once",
			addressSpace);

		VMCache* previousBlockedCache = NULL;
		if (_blockedCache != cache) {
			cache->AcquireRefLocked();
			cache->BlockPageWrites();
			previousBlockedCache = _blockedCache;
			_blockedCache = cache;
		}
		cacheChainLocker.Unlock();
		addressSpace->WriteUnlock();

		if (previousBlockedCache != NULL)
			unblock_page_writes(previousBlockedCache);
		wait_for_page_writes(cache, secondCacheOffset, secondSize);

		addressSpace->WriteLock();
		_waited = true;
		return B_OK;
	}

	// Unmap the cut range only. The pages behind it stay mapped and move to
	// the second area below: an I/O may have them wired (lock_memory_etc())
	// and find them through the page tables while it runs.
	unmap_pages(area, address, size);
	free_unused_paging_structures(area, address, size);

	// resize the area
	status_t error = addressSpace->ResizeArea(area, firstNewSize,
		allocationFlags);
	if (error != B_OK)
		return error;

	VMAreaPageProtections* secondProtections = NULL;

	// Try to allocate the new memory before making some hard to reverse
	// changes.
	if (area->page_protections != NULL) {
		error = area->page_protections->PrepareSplit(secondBase, secondSize,
			&secondProtections, allocationFlags);
		if (error != B_OK) {
			addressSpace->ResizeArea(area, oldSize, allocationFlags);
			return error;
		}
	}

	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = (void*)secondBase;
	addressRestrictions.address_specification = B_EXACT_ADDRESS;
	VMArea* secondArea;
	AutoLocker<VMCache> secondCacheLocker;

	if (onlyCacheUser) {
		// Create a new cache for the second area.
		VMCache* secondCache;
		error = VMCacheFactory::CreateAnonymousCache(secondCache,
			overcommitting, 0, 0,
			dynamic_cast<VMAnonymousNoSwapCache*>(cache) == NULL, priority);
		if (error != B_OK) {
			addressSpace->ResizeArea(area, oldSize, allocationFlags);
			VMAreaPageProtections::Delete(secondProtections, allocationFlags);
			return error;
		}

		secondCache->Lock();
		secondCacheLocker.SetTo(secondCache, true);
		secondCache->temporary = cache->temporary;
		secondCache->virtual_base = secondCacheOffset;

		size_t commitmentStolen = 0;
		if (!overcommitting && resizePriority != -1) {
			// Steal some of the original cache's commitment.
			const size_t steal = PAGE_ALIGN(secondSize);
			if (cache->Commitment() > (off_t)steal) {
				secondCache->TakeCommitmentFrom(cache, steal);
				commitmentStolen = steal;
			}
		}
		error = secondCache->Resize(secondCache->virtual_base + secondSize, resizePriority);

		if (error == B_OK) {
			if (cache->source != NULL)
				cache->source->AddConsumer(secondCache);

			// Transfer the concerned pages from the first cache.
			error = secondCache->Adopt(cache, secondCache->virtual_base, secondSize,
				secondCache->virtual_base);
		}

		if (error == B_OK) {
			// We no longer need the lower cache locks (and they can't be held
			// during the later Resize() anyway, since it could unlock temporarily.)
			cacheChainLocker.Unlock(cache);
			cacheChainLocker.SetTo(cache);

			// Map the second area.
			error = vm_map_cache(addressSpace, secondCache,
				secondCacheOffset, area->name, secondSize,
				area->wiring, area->protection, area->protection_max,
				REGION_NO_PRIVATE_MAP, CREATE_AREA_DONT_COMMIT_MEMORY,
				&addressRestrictions, kernel, &secondArea, NULL);
		}

		if (error != B_OK) {
			cache->TakeCommitmentFrom(secondCache, commitmentStolen);

			// Move the pages back.
			status_t readoptStatus = cache->Adopt(secondCache,
				secondCache->virtual_base, secondSize, secondCache->virtual_base);
			if (readoptStatus != B_OK) {
				// Some (swap) pages have not been moved back and will be lost
				// once the second cache is deleted.
				panic("failed to restore cache range: %s",
					strerror(readoptStatus));

				// TODO: Handle out of memory cases by freeing memory and
				// retrying.
			}

			secondCache->ReleaseRefLocked();
			addressSpace->ResizeArea(area, oldSize, allocationFlags);
			VMAreaPageProtections::Delete(secondProtections, allocationFlags);
			return error;
		}

		split_area_page_protections(area, secondArea, secondProtections,
			allocationFlags);

		// If the cache had other users before, it may have the wrong base.
		// (Let Resize() change commitment, so we don't try to increase
		// it in this step if we've taken some from this cache already.)
		error = cache->Rebase(area->cache_offset, -1);
		ASSERT_ALWAYS(error == B_OK);

		error = cache->Resize(cache->virtual_base + firstNewSize, resizePriority);
		ASSERT_ALWAYS(error == B_OK);

		if (resizePriority == -1) {
			// Adjust commitments.
			const off_t areaCommit = compute_area_page_commitment(area) * B_PAGE_SIZE;
			if (areaCommit < area->cache->Commitment()) {
				secondArea->cache->TakeCommitmentFrom(area->cache,
					area->cache->Commitment() - areaCommit);
			}
			area->cache->Commit(areaCommit, priority);

			const off_t secondCommit = compute_area_page_commitment(secondArea) * B_PAGE_SIZE;
			secondArea->cache->Commit(secondCommit, priority);
		}
	} else {
		// Reuse the existing cache.
		error = vm_map_cache(addressSpace, cache, secondCacheOffset,
			area->name, secondSize, area->wiring, area->protection,
			area->protection_max, REGION_NO_PRIVATE_MAP, 0,
			&addressRestrictions, kernel, &secondArea, NULL);
		if (error != B_OK) {
			addressSpace->ResizeArea(area, oldSize, allocationFlags);
			VMAreaPageProtections::Delete(secondProtections, allocationFlags);
			return error;
		}

		// We need a cache reference for the new area.
		cache->AcquireRefLocked();

		split_area_page_protections(area, secondArea, secondProtections,
			allocationFlags);
	}

	// Hand the second area its mappings and wired ranges.
	if (onlyCacheUser) {
		// Pages of the source caches may be mapped too.
		cacheChainLocker.LockAllSourceCaches();
	}
	if (area->wiring == B_NO_LOCK) {
		VMTranslationMap* map = addressSpace->TranslationMap();
		map->Lock();
		for (VMAreaMappings::Iterator it = area->mappings.GetIterator();
				vm_page_mapping* mapping = it.Next();) {
			if (virtual_page_address(area, mapping->page) < secondBase)
				continue;

			it.Remove();
			mapping->area = secondArea;
			secondArea->mappings.Add(mapping);
		}
		map->Unlock();
	}
	area->TransferWiredRanges(secondArea, secondBase);

	if (_secondArea != NULL)
		*_secondArea = secondArea;

	return B_OK;
}


template<typename LockerType>
static inline bool wait_if_address_range_is_wired(VMAddressSpace* addressSpace,
	addr_t base, size_t size, LockerType* locker);


/*!	A "locker" for wait_if_address_range_is_wired() that unlocks the given
	write locked address space.
*/
struct AddressSpaceWriteUnlocker {
	AddressSpaceWriteUnlocker(VMAddressSpace* addressSpace)
		:
		fAddressSpace(addressSpace)
	{
	}

	void Unlock()
	{
		fAddressSpace->WriteUnlock();
	}

private:
	VMAddressSpace*	fAddressSpace;
};


/*!	Deletes or cuts all areas in the given address range.
	The address space must be write-locked. The function may have to unlock it
	temporarily; it is locked again when the function returns. The caller must
	not hold any cache locks.
	The caller must ensure that no part of the given range is wired.
*/
status_t
vm_unmap_address_range(VMAddressSpace* addressSpace, addr_t address, addr_t size,
	bool kernel)
{
	size = PAGE_ALIGN(size);

	// cut_area() may block page writes of a cache to wait for them; it stays
	// blocked until we're done.
	struct PageWritesUnblocker {
		VMCache* cache = NULL;

		~PageWritesUnblocker()
		{
			if (cache != NULL)
				unblock_page_writes(cache);
		}
	} blocked;

	bool waited = false;
	while (true) {
		// Check, whether the caller is allowed to modify the concerned areas.
		if (!kernel) {
			for (VMAddressSpace::AreaRangeIterator it
					= addressSpace->GetAreaRangeIterator(address, size);
				VMArea* area = it.Next();) {

				if ((area->protection & B_KERNEL_AREA) != 0) {
					dprintf("vm_unmap_address_range: team %" B_PRId32 " tried "
						"to unmap range of kernel area %" B_PRId32 " (%s)\n",
						team_get_current_team_id(), area->id, area->name);
					return B_NOT_ALLOWED;
				}
			}
		}

		if (waited) {
			// cut_area() had unlocked the address space, so the caller's
			// check that the range isn't wired no longer holds.
			AddressSpaceWriteUnlocker unlocker(addressSpace);
			if (wait_if_address_range_is_wired(addressSpace, address, size,
					&unlocker)) {
				addressSpace->WriteLock();
				continue;
			}
		}

		waited = false;
		for (VMAddressSpace::AreaRangeIterator it
				= addressSpace->GetAreaRangeIterator(address, size);
			VMArea* area = it.Next();) {

			status_t error = cut_area(addressSpace, area, address, size, NULL,
				kernel, waited, blocked.cache);
			if (error != B_OK)
				return error;
				// Failing after already messing with areas is ugly, but we
				// can't do anything about it.
			if (waited)
				break;
		}

		if (!waited)
			return B_OK;
	}
}


static status_t
discard_area_range(VMArea* area, addr_t address, addr_t size, bool kernel)
{
	addr_t offset;
	if (!intersect_area(area, address, size, offset))
		return B_OK;

	// Userland can't touch kernel areas (the user area, the commpage). A
	// protection_max of 0 means no restriction, as in vm_set_area_protection().
	if (!kernel && ((area->protection & B_KERNEL_AREA) != 0
		|| (area->protection_max != 0
			&& (area->protection_max & B_WRITE_AREA) == 0))) {
		return B_NOT_ALLOWED;
	}

	// Shared mappings (MAP_SHARED, cloned) keep their data. Locked areas keep
	// their pages, which a driver may be using.
	if ((area->protection & B_SHARED_AREA) != 0 || area->wiring != B_NO_LOCK)
		return B_NOT_ALLOWED;

	VMCache* cache = vm_area_get_locked_cache(area);
	VMCacheChainLocker cacheChainLocker(cache);

	// Don't discard pages from non-anonymous caches.
	if (cache->type != CACHE_TYPE_RAM)
		return B_NOT_ALLOWED;
	ASSERT(cache->temporary);

	// TODO: If there are other consumers of the cache, we'd need to unmap those
	// pages too.
	if (cache->areas.First() != area || VMArea::CacheList::GetNext(area) != NULL
		|| !cache->consumers.IsEmpty()) {
		return B_NOT_SUPPORTED;
	}

	cacheChainLocker.LockAllSourceCaches();

	unmap_pages(area, address, size);

	ssize_t commitmentChange = 0;
	if (!cache->CanOvercommit() && area->page_protections != NULL) {
		// See if the commitment can be shrunken after the pages are discarded.
		const off_t areaCacheBase = area->Base() - area->cache_offset;
		const off_t endAddress = address + size;
		// like compute_area_page_commitment()
		const uint32 commitProtection
			= B_WRITE_AREA | (cache->source == NULL ? B_READ_AREA : 0);
		for (off_t pageAddress = address; pageAddress < endAddress; pageAddress += B_PAGE_SIZE) {
			if (cache->LookupPage(pageAddress - areaCacheBase) == NULL)
				continue;

			const bool isCommitted
				= (get_area_page_protection(area, pageAddress)
					& commitProtection) != 0;
			if (!isCommitted)
				commitmentChange -= B_PAGE_SIZE;
		}
	}

	// Since VMCache::Discard() can temporarily drop the lock, we must
	// unlock all lower caches to prevent locking order inversion.
	cacheChainLocker.Unlock(cache);
	cache->Discard(area->cache_offset + offset, size);

	if (commitmentChange != 0)
		cache->Commit(cache->Commitment() + commitmentChange, VM_PRIORITY_USER);

	cache->ReleaseRefAndUnlock();
	return B_OK;
}


static status_t
discard_address_range(VMAddressSpace* addressSpace, addr_t address, addr_t size,
	bool kernel)
{
	for (VMAddressSpace::AreaRangeIterator it
		= addressSpace->GetAreaRangeIterator(address, size);
			VMArea* area = it.Next();) {
		status_t error = discard_area_range(area, address, size, kernel);
		if (error != B_OK)
			return error;
	}

	return B_OK;
}


/*!	Returns whether one of the anonymous caches between \a cache and
	\a fileCache (exclusive, \c NULL for the end of the chain) holds the page
	at \a offset. All of these caches must be locked.
*/
static bool
is_page_in_anonymous_source(VMCache* cache, VMCache* fileCache, off_t offset)
{
	for (VMCache* source = cache->source; source != fileCache;
			source = source->source) {
		if (source->LookupPage(offset) != NULL || source->StoreHasPage(offset))
			return true;
	}
	return false;
}


/*!	Maps fresh zeroed pages into the not yet populated parts of the given range
	(MADV_WILLNEED), so that the first touch doesn't fault. Only private
	anonymous memory without source caches is handled; other areas, pages that
	already exist (or are swapped out) and inaccessible pages are skipped.
	It's a hint: it gives up when memory isn't readily available.
	Only the first kMaxPopulateSize bytes of the range are populated: Linux
	doesn't create pages for anonymous memory on MADV_WILLNEED at all, so
	callers may pass large ranges of which they touch only a little. Populating
	all of it would allocate and commit memory that might never be used.
	Must be called without any locks held.
*/
static void
populate_address_range(team_id team, addr_t address, addr_t size)
{
	// bound the work done with the locks held
	const addr_t kChunkSize = 128 * B_PAGE_SIZE;
	const addr_t kMaxPopulateSize = 256 * B_PAGE_SIZE;
	const addr_t end = address + std::min(size, kMaxPopulateSize);

	while (address < end) {
		AddressSpaceReadLocker locker(team);
		if (!locker.IsLocked())
			return;
		VMAddressSpace* addressSpace = locker.AddressSpace();

		VMArea* area = addressSpace->GetAreaRangeIterator(address,
			end - address).Next();
		if (area == NULL)
			return;

		const addr_t start = std::max(address, area->Base());
		const addr_t chunkEnd = std::min(std::min(end, start + kChunkSize),
			area->Base() + area->Size());
		address = chunkEnd;

		if (area->wiring != B_NO_LOCK)
			continue;

		VMTranslationMap* map = addressSpace->TranslationMap();
		const size_t reservePages = (chunkEnd - start) / B_PAGE_SIZE
			+ map->MaxPagesNeededToMap(start, chunkEnd - 1);
		vm_page_reservation reservation;
		if (!vm_page_try_reserve_pages(&reservation, reservePages,
				VM_PRIORITY_USER)) {
			return;
		}

		AreaCacheLocker cacheLocker(area);
		VMCache* cache = area->cache;
		if (cache->source != NULL || cache->type != CACHE_TYPE_RAM) {
			cacheLocker.Unlock();
			vm_page_unreserve_pages(&reservation);
			continue;
		}

		// Stop before Fault() fails to commit memory and logs that.
		if (cache->CanOvercommit() && vm_available_memory()
				< (off_t)(chunkEnd - start + VM_MEMORY_RESERVE_USER)) {
			cacheLocker.Unlock();
			vm_page_unreserve_pages(&reservation);
			return;
		}

		status_t status = B_OK;
		for (addr_t pageAddress = start; pageAddress < chunkEnd;
				pageAddress += B_PAGE_SIZE) {
			const uint32 protection
				= get_area_page_protection(area, pageAddress);
			if ((protection & (B_READ_AREA | B_WRITE_AREA)) == 0)
				continue;

			const off_t offset
				= pageAddress - area->Base() + area->cache_offset;
			if (cache->LookupPage(offset) != NULL
				|| cache->StoreHasPage(offset)) {
				continue;
			}

			// commits memory for overcommitting caches, checks guard pages
			status = cache->Fault(addressSpace, offset);
			if (status != B_BAD_HANDLER)
				break;

			vm_page* page = vm_page_allocate_page(&reservation,
				PAGE_STATE_ACTIVE | VM_PAGE_ALLOC_CLEAR);
			cache->InsertPage(page, offset);
			// if mapping fails, the page stays in the cache for a later fault
			status = map_page(area, page, pageAddress, protection,
				&reservation);
			DEBUG_PAGE_ACCESS_END(page);
			if (status != B_OK)
				break;
		}

		cacheLocker.Unlock();
		vm_page_unreserve_pages(&reservation);
		if (status != B_OK && status != B_BAD_HANDLER)
			return;
	}
}


/*! \brief Creates an area backed by \a cache in \a addressSpace.

	If \a mapping is \c REGION_PRIVATE_MAP, creates a new cache for private copies
	of pages.

	If \a cache's commitment is too small, it tries to commit more, unless
	\c CREATE_AREA_DONT_COMMIT_MEMORY is specified.

	You need to hold the lock of the cache and the write lock of the address
	space when calling this function.

	\note In case of error, the cache will be temporarily unlocked.

	If \a addressSpec is \c B_EXACT_ADDRESS and \c CREATE_AREA_UNMAP_ADDRESS_RANGE
	is specified, the caller must ensure that no part of the specified address range
	(base \c *_virtualAddress, size \a size) is wired. The cache will also be
	temporarily unlocked.
*/
status_t
vm_map_cache(VMAddressSpace* addressSpace, VMCache* cache, off_t offset,
	const char* areaName, addr_t size, int wiring, int protection,
	int protectionMax, int mapping,
	uint32 flags, const virtual_address_restrictions* addressRestrictions,
	bool kernel, VMArea** _area, void** _virtualAddress)
{
	TRACE(("vm_map_cache: aspace %p, cache %p, virtual %p, offset 0x%"
		B_PRIx64 ", size %" B_PRIuADDR ", addressSpec %" B_PRIu32 ", wiring %d"
		", protection %d, protectionMax %d, area %p, areaName '%s'\n",
		addressSpace, cache, addressRestrictions->address, offset, size,
		addressRestrictions->address_specification, wiring, protection,
		protectionMax, _area, areaName));
	cache->AssertLocked();

	if (size == 0) {
#if KDEBUG
		panic("vm_map_cache(): called with size=0 for area '%s'!",
			areaName);
#endif
		return B_BAD_VALUE;
	}
	if (offset < 0)
		return B_BAD_VALUE;

	uint32 allocationFlags = HEAP_DONT_WAIT_FOR_MEMORY
		| HEAP_DONT_LOCK_KERNEL_SPACE;
	int priority;
	if (addressSpace != VMAddressSpace::Kernel()) {
		priority = VM_PRIORITY_USER;
	} else if ((flags & CREATE_AREA_PRIORITY_VIP) != 0) {
		priority = VM_PRIORITY_VIP;
		allocationFlags |= HEAP_PRIORITY_VIP;
	} else
		priority = VM_PRIORITY_SYSTEM;

	VMArea* area = addressSpace->CreateArea(areaName, wiring, protection,
		allocationFlags);
	if (area == NULL)
		return B_NO_MEMORY;

	if (mapping != REGION_PRIVATE_MAP)
		area->protection_max = protectionMax & B_USER_PROTECTION;

	status_t status;

	// if this is a private map, we need to create a new cache
	// to handle the private copies of pages as they are written to
	VMCache* sourceCache = NULL;
	if (mapping == REGION_PRIVATE_MAP) {
		VMCache* newCache;

		// The new cache may be merged with an anonymous source, so it must be
		// of the same kind. (The caches of ramfs files are not swappable,
		// either, but they are never merged.)
		const bool swappable = cache->type != CACHE_TYPE_RAM
			|| dynamic_cast<VMAnonymousNoSwapCache*>(cache) == NULL;

		// create an anonymous cache
		status = VMCacheFactory::CreateAnonymousCache(newCache,
			(protection & B_STACK_AREA) != 0
				|| (protection & B_OVERCOMMITTING_AREA) != 0, 0,
			cache->GuardSize() / B_PAGE_SIZE, swappable, VM_PRIORITY_USER);
		if (status != B_OK)
			goto err1;

		newCache->Lock();
		newCache->temporary = 1;
		newCache->virtual_base = offset;
		newCache->virtual_end = offset + size;

		cache->AddConsumer(newCache);

		sourceCache = cache;
		cache = newCache;
	}

	if ((flags & CREATE_AREA_DONT_COMMIT_MEMORY) == 0) {
		uint32 commitProtection = B_WRITE_AREA | B_KERNEL_WRITE_AREA;
		if (cache->source == NULL)
			commitProtection |= B_READ_AREA | B_KERNEL_READ_AREA;

		if ((protection & commitProtection) != 0) {
			status = cache->SetMinimalCommitment(size, priority);
			if (status != B_OK)
				goto err2;
		}
	}

	// check to see if this address space has entered DELETE state
	if (addressSpace->IsBeingDeleted()) {
		// okay, someone is trying to delete this address space now, so we can't
		// insert the area, so back out
		status = B_BAD_TEAM_ID;
		goto err2;
	}

	if (addressRestrictions->address_specification == B_EXACT_ADDRESS
			&& (flags & CREATE_AREA_UNMAP_ADDRESS_RANGE) != 0) {
		// temporarily unlock the current cache since it might be mapped to
		// some existing area, and unmap_address_range also needs to lock that
		// cache to delete the area. It may also have to wait for the page
		// writer, which needs to lock the caches it writes pages of.
		cache->Unlock();
		if (sourceCache != NULL)
			sourceCache->Unlock();
		status = vm_unmap_address_range(addressSpace,
			(addr_t)addressRestrictions->address, size, kernel);
		cache->Lock();
		if (sourceCache != NULL)
			sourceCache->Lock();
		if (status != B_OK)
			goto err2;

		// The address space may have been unlocked meanwhile.
		if (addressSpace->IsBeingDeleted()) {
			status = B_BAD_TEAM_ID;
			goto err2;
		}
	}

	status = addressSpace->InsertArea(area, size, addressRestrictions,
		allocationFlags, _virtualAddress);
	if (status == B_NO_MEMORY
			&& addressRestrictions->address_specification == B_ANY_KERNEL_ADDRESS) {
		// Due to how many locks are held, we cannot wait here for space to be
		// freed up, but we can at least notify the low_resource handler.
		low_resource(B_KERNEL_RESOURCE_ADDRESS_SPACE, size, B_RELATIVE_TIMEOUT, 0);
	}
	if (status != B_OK)
		goto err2;

	// attach the cache to the area
	area->cache = cache;
	area->cache_offset = offset;

	// point the cache back to the area
	cache->InsertAreaLocked(area);
	if (mapping == REGION_PRIVATE_MAP)
		cache->Unlock();

	// insert the area in the global areas map
	status = VMAreas::Insert(area);
	if (status != B_OK)
		goto err3;

//	ktrace_printf("vm_map_cache: cache: %p (source: %p), \"%s\" -> %p",
//		cache, sourceCache, areaName, area);

	*_area = area;
	return B_OK;

err3:
	if (mapping != REGION_PRIVATE_MAP)
		cache->Unlock();
	cache->RemoveArea(area);
	area->cache = NULL;
	if (mapping != REGION_PRIVATE_MAP)
		cache->Lock();

	addressSpace->RemoveArea(area, allocationFlags);
err2:
	if (mapping == REGION_PRIVATE_MAP) {
		// We created this cache, so we must delete it again. Note, that we
		// need to temporarily unlock the source cache or we'll otherwise
		// deadlock, since VMCache::_RemoveConsumer() will try to lock it, too.
		if (sourceCache != NULL)
			sourceCache->Unlock();
		cache->ReleaseRefAndUnlock();
		if (sourceCache != NULL)
			sourceCache->Lock();
	}
err1:
	addressSpace->DeleteArea(area, allocationFlags);
	return status;
}


/*!	Equivalent to wait_if_area_range_is_wired(area, area->Base(), area->Size(),
	  locker1, locker2).
*/
template<typename LockerType1, typename LockerType2>
static inline bool
wait_if_area_is_wired(VMArea* area, LockerType1* locker1, LockerType2* locker2)
{
	area->cache->AssertLocked();

	VMAreaUnwiredWaiter waiter;
	if (!area->AddWaiterIfWired(&waiter))
		return false;

	// unlock everything and wait
	if (locker1 != NULL)
		locker1->Unlock();
	if (locker2 != NULL)
		locker2->Unlock();

	waiter.waitEntry.Wait();

	return true;
}


/*!	Checks whether the given area has any wired ranges intersecting with the
	specified range and waits, if so.

	When it has to wait, the function calls \c Unlock() on both \a locker1
	and \a locker2, if given.
	The area's top cache must be locked and must be unlocked as a side effect
	of calling \c Unlock() on either \a locker1 or \a locker2.

	If the function does not have to wait it does not modify or unlock any
	object.

	\param area The area to be checked.
	\param base The base address of the range to check.
	\param size The size of the address range to check.
	\param locker1 An object to be unlocked when before starting to wait (may
		be \c NULL).
	\param locker2 An object to be unlocked when before starting to wait (may
		be \c NULL).
	\return \c true, if the function had to wait, \c false otherwise.
*/
template<typename LockerType1, typename LockerType2>
static inline bool
wait_if_area_range_is_wired(VMArea* area, addr_t base, size_t size,
	LockerType1* locker1, LockerType2* locker2)
{
	area->cache->AssertLocked();

	VMAreaUnwiredWaiter waiter;
	if (!area->AddWaiterIfWired(&waiter, base, size))
		return false;

	// unlock everything and wait
	if (locker1 != NULL)
		locker1->Unlock();
	if (locker2 != NULL)
		locker2->Unlock();

	waiter.waitEntry.Wait();

	return true;
}


/*!	Checks whether the given address space has any wired ranges intersecting
	with the specified range and waits, if so.

	Similar to wait_if_area_range_is_wired(), with the following differences:
	- All areas intersecting with the range are checked (respectively all until
	  one is found that contains a wired range intersecting with the given
	  range).
	- The given address space must at least be read-locked and must be unlocked
	  when \c Unlock() is called on \a locker.
	- None of the areas' caches are allowed to be locked.
*/
template<typename LockerType>
static inline bool
wait_if_address_range_is_wired(VMAddressSpace* addressSpace, addr_t base,
	size_t size, LockerType* locker)
{
	VMAddressSpace::AreaRangeIterator it = addressSpace->GetAreaRangeIterator(base, size);
	while (VMArea* area = it.Next()) {
		AreaCacheLocker cacheLocker(area);
		if (wait_if_area_range_is_wired(area, base, size, locker, &cacheLocker))
			return true;
	}

	return false;
}


status_t
vm_block_address_range(const char* name, void* address, addr_t size)
{
	AddressSpaceWriteLocker locker;
	status_t status = locker.SetTo(VMAddressSpace::KernelID());
	if (status != B_OK)
		return status;

	VMAddressSpace* addressSpace = locker.AddressSpace();

	VMCache* cache;
	status = VMCacheFactory::CreateNullCache(VM_PRIORITY_SYSTEM, cache);
	if (status != B_OK)
		return status;

	cache->temporary = 1;
	cache->virtual_end = size;
	cache->Lock();

	VMArea* area;
	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = address;
	addressRestrictions.address_specification = B_EXACT_ADDRESS;
	status = vm_map_cache(addressSpace, cache, 0, name, size,
		B_NO_LOCK, 0, REGION_NO_PRIVATE_MAP, 0, CREATE_AREA_DONT_COMMIT_MEMORY,
		&addressRestrictions, true, &area, NULL);
	if (status != B_OK) {
		cache->ReleaseRefAndUnlock();
		return status;
	}

	cache->Unlock();
	area->cache_type = CACHE_TYPE_NULL;
	return area->id;
}


status_t
vm_unreserve_address_range(team_id team, void* address, addr_t size)
{
	AddressSpaceWriteLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	VMAddressSpace* addressSpace = locker.AddressSpace();
	return addressSpace->UnreserveAddressRange((addr_t)address, size,
		addressSpace == VMAddressSpace::Kernel()
			? HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE : 0);
}


status_t
vm_reserve_address_range(team_id team, void** _address, uint32 addressSpec,
	addr_t size, uint32 flags)
{
	if (size == 0)
		return B_BAD_VALUE;

	AddressSpaceWriteLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *_address;
	addressRestrictions.address_specification = addressSpec;
	VMAddressSpace* addressSpace = locker.AddressSpace();
	return addressSpace->ReserveAddressRange(size, &addressRestrictions, flags,
		addressSpace == VMAddressSpace::Kernel()
			? HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE : 0,
		_address);
}


/*! \brief Creates an anonymous area in \a team's address space.

	A new cache (marked \c temporary) will be created for it.

	See \c create_area and \c vm_map_cache for more information on the
	behavior of the various options.
*/
area_id
vm_create_anonymous_area(team_id team, const char *name, addr_t size,
	uint32 wiring, uint32 protection, uint32 flags, addr_t guardSize,
	const virtual_address_restrictions* virtualAddressRestrictions,
	const physical_address_restrictions* physicalAddressRestrictions,
	bool kernel, void** _address)
{
	VMArea* area;
	VMCache* cache;
	vm_page* page = NULL;
	bool isStack = (protection & B_STACK_AREA) != 0;
	page_num_t guardPages;
	bool canOvercommit = false;
	uint32 pageAllocFlags = (flags & CREATE_AREA_DONT_CLEAR) == 0
		? VM_PAGE_ALLOC_CLEAR : 0;

	TRACE(("create_anonymous_area [%" B_PRId32 "] %s: size 0x%" B_PRIxADDR "\n",
		team, name, size));

	size = PAGE_ALIGN(size);
	guardSize = PAGE_ALIGN(guardSize);
	guardPages = guardSize / B_PAGE_SIZE;

	if (size == 0 || size < guardSize)
		return B_BAD_VALUE;

	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	if (isStack || (protection & B_OVERCOMMITTING_AREA) != 0)
		canOvercommit = true;

#ifdef DEBUG_KERNEL_STACKS
	if ((protection & B_KERNEL_STACK_AREA) != 0)
		isStack = true;
#endif

	// check parameters
	switch (virtualAddressRestrictions->address_specification) {
		case B_ANY_ADDRESS:
		case B_EXACT_ADDRESS:
		case B_BASE_ADDRESS:
		case B_ANY_KERNEL_ADDRESS:
		case B_ANY_KERNEL_BLOCK_ADDRESS:
		case B_RANDOMIZED_ANY_ADDRESS:
		case B_RANDOMIZED_BASE_ADDRESS:
			break;

		default:
			return B_BAD_VALUE;
	}

	// If low or high physical address restrictions are given, we force
	// B_CONTIGUOUS wiring, since only then we'll use
	// vm_page_allocate_page_run() which deals with those restrictions.
	if (physicalAddressRestrictions->low_address != 0
		|| physicalAddressRestrictions->high_address != 0) {
		wiring = B_CONTIGUOUS;
	}

	physical_address_restrictions stackPhysicalRestrictions;
	bool doReserveMemory = false;
	addr_t reservedMemory = 0;
	switch (wiring) {
		case B_NO_LOCK:
			break;
		case B_FULL_LOCK:
		case B_LAZY_LOCK:
		case B_CONTIGUOUS:
			doReserveMemory = true;
			break;
		case B_LOMEM:
			stackPhysicalRestrictions = *physicalAddressRestrictions;
			stackPhysicalRestrictions.high_address = 16 * 1024 * 1024;
			physicalAddressRestrictions = &stackPhysicalRestrictions;
			wiring = B_CONTIGUOUS;
			doReserveMemory = true;
			break;
		case B_32_BIT_FULL_LOCK:
			if (B_HAIKU_PHYSICAL_BITS <= 32
				|| (uint64)vm_page_max_address() < (uint64)1 << 32) {
				wiring = B_FULL_LOCK;
				doReserveMemory = true;
				break;
			}
			// TODO: We don't really support this mode efficiently. Just fall
			// through for now ...
		case B_32_BIT_CONTIGUOUS:
#if B_HAIKU_PHYSICAL_BITS > 32
				if (vm_page_max_address() >= (phys_addr_t)1 << 32) {
					stackPhysicalRestrictions = *physicalAddressRestrictions;
					stackPhysicalRestrictions.high_address
						= (phys_addr_t)1 << 32;
					physicalAddressRestrictions = &stackPhysicalRestrictions;
				}
#endif
			wiring = B_CONTIGUOUS;
			doReserveMemory = true;
			break;
		case B_ALREADY_WIRED:
			// Only for the kernel, while it starts.
			if (!kernel || !gKernelStartup)
				return B_BAD_VALUE;
			// The used memory will already be accounted for.
			reservedMemory = size;
			break;
		default:
			return B_BAD_VALUE;
	}

	// Optimization: For a single-page contiguous allocation without low/high
	// memory restriction B_FULL_LOCK wiring suffices.
	if (wiring == B_CONTIGUOUS && size == B_PAGE_SIZE
		&& physicalAddressRestrictions->low_address == 0
		&& physicalAddressRestrictions->high_address == 0) {
		wiring = B_FULL_LOCK;
	}

	// For full lock or contiguous areas we're also going to map the pages and
	// thus need to reserve pages for the mapping backend upfront.
	addr_t reservedMapPages = 0;
	if (wiring == B_FULL_LOCK || wiring == B_CONTIGUOUS) {
		AddressSpaceWriteLocker locker;
		status_t status = locker.SetTo(team);
		if (status != B_OK)
			return status;

		VMTranslationMap* map = locker.AddressSpace()->TranslationMap();
		reservedMapPages = map->MaxPagesNeededToMap(0, size - 1);
	}

	int priority;
	if (team != VMAddressSpace::KernelID())
		priority = VM_PRIORITY_USER;
	else if ((flags & CREATE_AREA_PRIORITY_VIP) != 0)
		priority = VM_PRIORITY_VIP;
	else
		priority = VM_PRIORITY_SYSTEM;

	// Reserve memory before acquiring the address space lock. This reduces the
	// chances of failure, since while holding the write lock to the address
	// space (if it is the kernel address space that is), the low memory handler
	// won't be able to free anything for us.
	if (doReserveMemory) {
		bigtime_t timeout = (flags & CREATE_AREA_DONT_WAIT) != 0 ? 0 : 1000000;
		if (vm_try_reserve_memory(size, priority, timeout) != B_OK)
			return B_NO_MEMORY;
		reservedMemory = size;
		// TODO: We don't reserve the memory for the pages for the page
		// directories/tables. We actually need to do since we currently don't
		// reclaim them (and probably can't reclaim all of them anyway). Thus
		// there are actually less physical pages than there should be, which
		// can get the VM into trouble in low memory situations.
	}

	AddressSpaceWriteLocker locker;
	VMAddressSpace* addressSpace;

	// For full lock areas reserve the pages before locking the address
	// space. E.g. block caches can't release their memory while we hold the
	// address space lock.
	page_num_t reservedPages = reservedMapPages;
	if (wiring == B_FULL_LOCK)
		reservedPages += size / B_PAGE_SIZE;

	vm_page_reservation reservation;
	if (reservedPages > 0) {
		if ((flags & CREATE_AREA_DONT_WAIT) != 0) {
			if (!vm_page_try_reserve_pages(&reservation, reservedPages,
					priority)) {
				reservedPages = 0;
				status = B_WOULD_BLOCK;
				goto err0;
			}
		} else if (!vm_page_reserve_pages_killable(&reservation,
				reservedPages, priority)) {
			// killed while waiting
			reservedPages = 0;
			status = B_INTERRUPTED;
			goto err0;
		}
	}

	if (wiring == B_CONTIGUOUS) {
		// we try to allocate the page run here upfront as this may easily
		// fail for obvious reasons
		page = vm_page_allocate_page_run(PAGE_STATE_WIRED | pageAllocFlags,
			size / B_PAGE_SIZE, physicalAddressRestrictions, priority);
		if (page == NULL) {
			status = B_NO_MEMORY;
			goto err0;
		}
	}

	// Lock the address space and, if B_EXACT_ADDRESS and
	// CREATE_AREA_UNMAP_ADDRESS_RANGE were specified, ensure the address range
	// is not wired.
	do {
		status = locker.SetTo(team);
		if (status != B_OK)
			goto err1;

		addressSpace = locker.AddressSpace();
	} while (virtualAddressRestrictions->address_specification
			== B_EXACT_ADDRESS
		&& (flags & CREATE_AREA_UNMAP_ADDRESS_RANGE) != 0
		&& wait_if_address_range_is_wired(addressSpace,
			(addr_t)virtualAddressRestrictions->address, size, &locker));

	// create an anonymous cache
	// if it's a stack, make sure that two pages are available at least
	status = VMCacheFactory::CreateAnonymousCache(cache, canOvercommit,
		isStack ? (min_c(2, size / B_PAGE_SIZE - guardPages)) : 0, guardPages,
		wiring == B_NO_LOCK, priority);
	if (status != B_OK)
		goto err1;

	cache->temporary = 1;
	cache->virtual_end = size;

	if (reservedMemory != 0) {
		VMAnonymousNoSwapCache* noSwapCache = dynamic_cast<VMAnonymousNoSwapCache*>(cache);
		noSwapCache->committed_size = reservedMemory;
		reservedMemory = 0;
	}

	cache->Lock();

	status = vm_map_cache(addressSpace, cache, 0, name, size, wiring,
		protection, 0, REGION_NO_PRIVATE_MAP, flags,
		virtualAddressRestrictions, kernel, &area, _address);

	if (status != B_OK) {
		cache->ReleaseRefAndUnlock();
		goto err1;
	}

	locker.DegradeToReadLock();

	switch (wiring) {
		case B_NO_LOCK:
		case B_LAZY_LOCK:
			// do nothing - the pages are mapped in as needed
			break;

		case B_FULL_LOCK:
		{
			// Allocate and map all pages for this area

			off_t offset = 0;
			for (addr_t address = area->Base();
					address < area->Base() + (area->Size() - 1);
					address += B_PAGE_SIZE, offset += B_PAGE_SIZE) {
#ifdef DEBUG_KERNEL_STACKS
#	ifdef STACK_GROWS_DOWNWARDS
				if (isStack && address < area->Base()
						+ KERNEL_STACK_GUARD_PAGES * B_PAGE_SIZE)
#	else
				if (isStack && address >= area->Base() + area->Size()
						- KERNEL_STACK_GUARD_PAGES * B_PAGE_SIZE)
#	endif
					continue;
#endif
				vm_page* page = vm_page_allocate_page(&reservation,
					PAGE_STATE_WIRED | pageAllocFlags);
				cache->InsertPage(page, offset);
				map_page(area, page, address, protection, &reservation);

				DEBUG_PAGE_ACCESS_END(page);
			}

			break;
		}

		case B_ALREADY_WIRED:
		{
			// The pages should already be mapped. This is only really useful
			// during boot time. Find the appropriate vm_page objects and stick
			// them in the cache object.
			VMTranslationMap* map = addressSpace->TranslationMap();
			off_t offset = 0;

			if (!gKernelStartup)
				panic("ALREADY_WIRED flag used outside kernel startup\n");

			map->Lock();

			for (addr_t virtualAddress = area->Base();
					virtualAddress < area->Base() + (area->Size() - 1);
					virtualAddress += B_PAGE_SIZE, offset += B_PAGE_SIZE) {
				phys_addr_t physicalAddress;
				uint32 flags;
				status = map->Query(virtualAddress, &physicalAddress, &flags);
				if (status < B_OK) {
					panic("looking up mapping failed for va 0x%lx\n",
						virtualAddress);
				}
				page = vm_lookup_page(physicalAddress / B_PAGE_SIZE);
				if (page == NULL) {
					panic("looking up page failed for pa %#" B_PRIxPHYSADDR
						"\n", physicalAddress);
				}

				DEBUG_PAGE_ACCESS_START(page);

				cache->InsertPage(page, offset);
				increment_page_wired_count(page);
				vm_page_set_state(page, PAGE_STATE_WIRED);
				page->busy = false;

				DEBUG_PAGE_ACCESS_END(page);
			}

			map->Unlock();
			break;
		}

		case B_CONTIGUOUS:
		{
			// We have already allocated our continuous pages run, so we can now
			// just map them in the address space
			VMTranslationMap* map = addressSpace->TranslationMap();
			phys_addr_t physicalAddress
				= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;
			addr_t virtualAddress = area->Base();
			off_t offset = 0;

			map->Lock();

			for (virtualAddress = area->Base(); virtualAddress < area->Base()
					+ (area->Size() - 1); virtualAddress += B_PAGE_SIZE,
					offset += B_PAGE_SIZE, physicalAddress += B_PAGE_SIZE) {
				page = vm_lookup_page(physicalAddress / B_PAGE_SIZE);
				if (page == NULL)
					panic("couldn't lookup physical page just allocated\n");

				status = map->Map(virtualAddress, physicalAddress, protection,
					area->MemoryType(), &reservation);
				if (status < B_OK)
					panic("couldn't map physical page in page run\n");

				cache->InsertPage(page, offset);
				increment_page_wired_count(page);

				DEBUG_PAGE_ACCESS_END(page);
			}

			map->Unlock();
			break;
		}

		default:
			break;
	}

	cache->Unlock();

	if (reservedPages > 0)
		vm_page_unreserve_pages(&reservation);

	TRACE(("vm_create_anonymous_area: done\n"));

	area->cache_type = CACHE_TYPE_RAM;
	return area->id;

err1:
	if (wiring == B_CONTIGUOUS) {
		// we had reserved the area space upfront...
		phys_addr_t pageNumber = page->physical_page_number;
		int32 i;
		for (i = size / B_PAGE_SIZE; i-- > 0; pageNumber++) {
			page = vm_lookup_page(pageNumber);
			if (page == NULL)
				panic("couldn't lookup physical page just allocated\n");

			vm_page_free(NULL, page);
		}
	}

err0:
	if (reservedPages > 0)
		vm_page_unreserve_pages(&reservation);
	if (reservedMemory > 0)
		vm_unreserve_memory(reservedMemory);

	ASSERT(wiring != B_ALREADY_WIRED);

	return status;
}


area_id
vm_map_physical_memory(team_id team, const char* name, void** _address,
	uint32 addressSpec, addr_t size, uint32 protection,
	phys_addr_t physicalAddress, bool alreadyWired)
{
	VMArea* area;
	VMCache* cache;
	addr_t mapOffset;

	TRACE(("vm_map_physical_memory(aspace = %" B_PRId32 ", \"%s\", virtual = %p"
		", spec = %" B_PRIu32 ", size = %" B_PRIxADDR ", protection = %"
		B_PRIu32 ", phys = %#" B_PRIxPHYSADDR ")\n", team, name, *_address,
		addressSpec, size, protection, physicalAddress));

	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	AddressSpaceWriteLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	// if the physical address is somewhat inside a page,
	// move the actual area down to align on a page boundary
	mapOffset = physicalAddress % B_PAGE_SIZE;
	size += mapOffset;
	physicalAddress -= mapOffset;

	size = PAGE_ALIGN(size);

	// create a device cache
	status = VMCacheFactory::CreateDeviceCache(cache, physicalAddress);
	if (status != B_OK)
		return status;

	cache->virtual_end = size;

	cache->Lock();

	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *_address;
	addressRestrictions.address_specification = addressSpec & ~B_MEMORY_TYPE_MASK;
	status = vm_map_cache(locker.AddressSpace(), cache, 0, name, size,
		B_FULL_LOCK, protection, 0, REGION_NO_PRIVATE_MAP, CREATE_AREA_DONT_COMMIT_MEMORY,
		&addressRestrictions, true, &area, _address);

	if (status < B_OK)
		cache->ReleaseRefLocked();

	cache->Unlock();

	if (status == B_OK) {
		// Set requested memory type -- default to uncached, but allow
		// that to be overridden by ranges that may already exist.
		uint32 memoryType = addressSpec & B_MEMORY_TYPE_MASK;
		const bool weak = (memoryType == 0);
		if (weak)
			memoryType = B_UNCACHED_MEMORY;

		status = arch_vm_set_memory_type(area, physicalAddress, memoryType,
			weak ? &memoryType : NULL);

		area->SetMemoryType(memoryType);

		if (status != B_OK)
			delete_area(locker.AddressSpace(), area, false);
	}

	if (status != B_OK)
		return status;

	VMTranslationMap* map = locker.AddressSpace()->TranslationMap();

	if (alreadyWired) {
		// The area is already mapped, but possibly not with the right
		// memory type.
		map->Lock();
		map->ProtectArea(area, area->protection);
		map->Unlock();
	} else {
		// Map the area completely.

		// reserve pages needed for the mapping
		size_t reservePages = map->MaxPagesNeededToMap(area->Base(),
			area->Base() + (size - 1));
		vm_page_reservation reservation;
		vm_page_reserve_pages(&reservation, reservePages,
			team == VMAddressSpace::KernelID()
				? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);

		map->Lock();

		for (addr_t offset = 0; offset < size; offset += B_PAGE_SIZE) {
			map->Map(area->Base() + offset, physicalAddress + offset,
				protection, area->MemoryType(), &reservation);
		}

		map->Unlock();

		vm_page_unreserve_pages(&reservation);
	}

	// modify the pointer returned to be offset back into the new area
	// the same way the physical address in was offset
	*_address = (void*)((addr_t)*_address + mapOffset);

	area->cache_type = CACHE_TYPE_DEVICE;
	return area->id;
}


/*!	Don't use!
	TODO: This function was introduced to map physical page vecs to
	contiguous virtual memory in IOBuffer::GetNextVirtualVec(). It does
	use a device cache and does not track vm_page::wired_count!
*/
area_id
vm_map_physical_memory_vecs(team_id team, const char* name, void** _address,
	uint32 addressSpec, addr_t* _size, uint32 protection,
	struct generic_io_vec* vecs, uint32 vecCount)
{
	TRACE(("vm_map_physical_memory_vecs(team = %" B_PRId32 ", \"%s\", virtual "
		"= %p, spec = %" B_PRIu32 ", _size = %p, protection = %" B_PRIu32 ", "
		"vecs = %p, vecCount = %" B_PRIu32 ")\n", team, name, *_address,
		addressSpec, _size, protection, vecs, vecCount));

	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	if ((addressSpec & B_MEMORY_TYPE_MASK) != 0)
		return B_NOT_SUPPORTED;

	AddressSpaceWriteLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	if (vecCount == 0)
		return B_BAD_VALUE;

	addr_t size = 0;
	for (uint32 i = 0; i < vecCount; i++) {
		if (vecs[i].base % B_PAGE_SIZE != 0
			|| vecs[i].length % B_PAGE_SIZE != 0) {
			return B_BAD_VALUE;
		}

		size += vecs[i].length;
	}

	// create a device cache
	VMCache* cache;
	status_t result = VMCacheFactory::CreateDeviceCache(cache, vecs[0].base);
	if (result != B_OK)
		return result;

	cache->virtual_end = size;

	cache->Lock();

	VMArea* area;
	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *_address;
	addressRestrictions.address_specification = addressSpec & ~B_MEMORY_TYPE_MASK;
	result = vm_map_cache(locker.AddressSpace(), cache, 0, name, size,
		B_FULL_LOCK, protection, 0, REGION_NO_PRIVATE_MAP, CREATE_AREA_DONT_COMMIT_MEMORY,
		&addressRestrictions, true, &area, _address);

	if (result != B_OK)
		cache->ReleaseRefLocked();

	cache->Unlock();

	if (result != B_OK)
		return result;

	VMTranslationMap* map = locker.AddressSpace()->TranslationMap();
	size_t reservePages = map->MaxPagesNeededToMap(area->Base(),
		area->Base() + (size - 1));

	vm_page_reservation reservation;
	vm_page_reserve_pages(&reservation, reservePages,
			team == VMAddressSpace::KernelID()
				? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);
	map->Lock();

	uint32 vecIndex = 0;
	size_t vecOffset = 0;
	for (addr_t offset = 0; offset < size; offset += B_PAGE_SIZE) {
		while (vecOffset >= vecs[vecIndex].length && vecIndex < vecCount) {
			vecOffset = 0;
			vecIndex++;
		}

		if (vecIndex >= vecCount)
			break;

		map->Map(area->Base() + offset, vecs[vecIndex].base + vecOffset,
			protection, area->MemoryType(), &reservation);

		vecOffset += B_PAGE_SIZE;
	}

	map->Unlock();
	vm_page_unreserve_pages(&reservation);

	if (_size != NULL)
		*_size = size;

	area->cache_type = CACHE_TYPE_DEVICE;
	return area->id;
}


area_id
vm_create_null_area(team_id team, const char* name, void** address,
	uint32 addressSpec, addr_t size, uint32 flags)
{
	size = PAGE_ALIGN(size);

	// Lock the address space and, if B_EXACT_ADDRESS and
	// CREATE_AREA_UNMAP_ADDRESS_RANGE were specified, ensure the address range
	// is not wired.
	AddressSpaceWriteLocker locker;
	do {
		if (locker.SetTo(team) != B_OK)
			return B_BAD_TEAM_ID;
	} while (addressSpec == B_EXACT_ADDRESS
		&& (flags & CREATE_AREA_UNMAP_ADDRESS_RANGE) != 0
		&& wait_if_address_range_is_wired(locker.AddressSpace(),
			(addr_t)*address, size, &locker));

	// create a null cache
	int priority = (flags & CREATE_AREA_PRIORITY_VIP) != 0
		? VM_PRIORITY_VIP : VM_PRIORITY_SYSTEM;
	VMCache* cache;
	status_t status = VMCacheFactory::CreateNullCache(priority, cache);
	if (status != B_OK)
		return status;

	cache->temporary = 1;
	cache->virtual_end = size;

	cache->Lock();

	VMArea* area;
	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *address;
	addressRestrictions.address_specification = addressSpec;
	status = vm_map_cache(locker.AddressSpace(), cache, 0, name, size,
		B_LAZY_LOCK, B_KERNEL_READ_AREA, B_KERNEL_READ_AREA,
		REGION_NO_PRIVATE_MAP, flags | CREATE_AREA_DONT_COMMIT_MEMORY,
		&addressRestrictions, true, &area, address);

	if (status < B_OK) {
		cache->ReleaseRefAndUnlock();
		return status;
	}

	cache->Unlock();

	area->cache_type = CACHE_TYPE_NULL;
	return area->id;
}


/*!	Creates the vnode cache for the specified \a vnode.
	The vnode has to be marked busy when calling this function.
*/
status_t
vm_create_vnode_cache(struct vnode *vnode, ModifiedPageQueue* queue,
	VMCache **cache)
{
	return VMCacheFactory::CreateVnodeCache(*cache, vnode, queue);
}


/*!	\a cache must be locked. The area's address space must be read-locked.
*/
static void
pre_map_area_pages(VMArea* area, VMCache* cache,
	vm_page_reservation* reservation, int32 maxCount)
{
	addr_t baseAddress = area->Base();
	addr_t cacheOffset = area->cache_offset;
	page_num_t firstPage = cacheOffset / B_PAGE_SIZE;
	page_num_t endPage = firstPage + area->Size() / B_PAGE_SIZE;

	VMCachePagesTree::Iterator it = cache->pages.GetIterator(firstPage, true, true);
	vm_page* page;
	while ((page = it.Next()) != NULL && maxCount > 0) {
		if (page->cache_offset >= endPage)
			break;

		// skip busy and inactive pages
		if (page->busy || (page->usage_count == 0 && !page->accessed))
			continue;

		DEBUG_PAGE_ACCESS_START(page);
		map_page(area, page,
			baseAddress + (page->cache_offset * B_PAGE_SIZE - cacheOffset),
			B_READ_AREA | B_KERNEL_READ_AREA, reservation);
		maxCount--;
		DEBUG_PAGE_ACCESS_END(page);
	}
}


/*!	Will map the file specified by \a fd to an area in memory.
	The file will be mirrored beginning at the specified \a offset. The
	\a offset and \a size arguments have to be page aligned.
*/
static area_id
_vm_map_file(team_id team, const char* name, void** _address,
	uint32 addressSpec, size_t size, uint32 protection, uint32 mapping,
	bool unmapAddressRange, int fd, off_t offset, bool kernel)
{
	// TODO: for binary files, we want to make sure that they get the
	//	copy of a file at a given time, ie. later changes should not
	//	make it into the mapped copy -- this will need quite some changes
	//	to be done in a nice way
	TRACE(("_vm_map_file(fd = %d, offset = %" B_PRIdOFF ", size = %lu, mapping "
		"%" B_PRIu32 ")\n", fd, offset, size, mapping));

	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	if ((offset % B_PAGE_SIZE) != 0)
		return B_BAD_VALUE;
	size = PAGE_ALIGN(size);

	if (mapping == REGION_NO_PRIVATE_MAP)
		protection |= B_SHARED_AREA;
	if (addressSpec != B_EXACT_ADDRESS)
		unmapAddressRange = false;

	uint32 mappingFlags = 0;
	if (unmapAddressRange)
		mappingFlags |= CREATE_AREA_UNMAP_ADDRESS_RANGE;

	if (fd < 0) {
		virtual_address_restrictions virtualRestrictions = {};
		virtualRestrictions.address = *_address;
		virtualRestrictions.address_specification = addressSpec;
		physical_address_restrictions physicalRestrictions = {};
		return vm_create_anonymous_area(team, name, size, B_NO_LOCK, protection,
			mappingFlags, 0, &virtualRestrictions, &physicalRestrictions, kernel,
			_address);
	}

	// get the open flags of the FD
	file_descriptor* descriptor = get_fd(get_current_io_context(kernel), fd);
	if (descriptor == NULL)
		return EBADF;
	int32 openMode = descriptor->open_mode;
	put_fd(descriptor);

	// The FD must open for reading at any rate. For shared mapping with write
	// access, additionally the FD must be open for writing.
	if ((openMode & O_ACCMODE) == O_WRONLY
		|| ((protection & B_SHARED_AREA) != 0
			&& (protection & (B_WRITE_AREA | B_KERNEL_WRITE_AREA)) != 0
			&& (openMode & O_ACCMODE) == O_RDONLY)) {
		return EACCES;
	}

	uint32 protectionMax = 0;
	if (mapping == REGION_NO_PRIVATE_MAP) {
		if ((openMode & O_ACCMODE) == O_RDWR)
			protectionMax = protection | B_USER_PROTECTION;
		else
			protectionMax = protection | (B_USER_PROTECTION & ~B_WRITE_AREA);
	}

	// get the vnode for the object, this also grabs a ref to it
	struct vnode* vnode = NULL;
	status = vfs_get_vnode_from_fd(fd, kernel, &vnode);
	if (status < B_OK)
		return status;
	VnodePutter vnodePutter(vnode);

	// If we're going to pre-map pages, we need to reserve the pages needed by
	// the mapping backend upfront.
	page_num_t reservedPreMapPages = 0;
	vm_page_reservation reservation;
	if ((protection & B_READ_AREA) != 0) {
		AddressSpaceWriteLocker locker;
		status = locker.SetTo(team);
		if (status != B_OK)
			return status;

		VMTranslationMap* map = locker.AddressSpace()->TranslationMap();
		reservedPreMapPages = map->MaxPagesNeededToMap(0, size - 1);

		locker.Unlock();

		vm_page_reserve_pages(&reservation, reservedPreMapPages,
			team == VMAddressSpace::KernelID()
				? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);
	}

	struct PageUnreserver {
		PageUnreserver(vm_page_reservation* reservation)
			:
			fReservation(reservation)
		{
		}

		~PageUnreserver()
		{
			if (fReservation != NULL)
				vm_page_unreserve_pages(fReservation);
		}

		vm_page_reservation* fReservation;
	} pageUnreserver(reservedPreMapPages > 0 ? &reservation : NULL);

	// Lock the address space and, if the specified address range shall be
	// unmapped, ensure it is not wired.
	AddressSpaceWriteLocker locker;
	do {
		if (locker.SetTo(team) != B_OK)
			return B_BAD_TEAM_ID;
	} while (unmapAddressRange
		&& wait_if_address_range_is_wired(locker.AddressSpace(),
			(addr_t)*_address, size, &locker));

	// TODO: this only works for file systems that use the file cache
	VMCache* cache;
	status = vfs_get_vnode_cache(vnode, &cache, false);
	if (status < B_OK)
		return status;

	cache->Lock();

	if (mapping != REGION_PRIVATE_MAP && (cache->virtual_base > offset
			|| PAGE_ALIGN(cache->virtual_end) < (off_t)(offset + size))) {
		cache->ReleaseRefAndUnlock();
		return B_BAD_VALUE;
	}

	VMArea* area;
	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *_address;
	addressRestrictions.address_specification = addressSpec;
	status = vm_map_cache(locker.AddressSpace(), cache, offset, name, size,
		0, protection, protectionMax, mapping, mappingFlags,
		&addressRestrictions, kernel, &area, _address);

	if (status != B_OK || mapping == REGION_PRIVATE_MAP) {
		// vm_map_cache() cannot know we no longer need the ref
		cache->ReleaseRefLocked();
	}

	if (status == B_OK && (protection & B_READ_AREA) != 0 && cache->page_count > 0) {
		// Pre-map up to 1 MB for every time the cache has been faulted "in full".
		pre_map_area_pages(area, cache, &reservation,
			(cache->FaultCount() / cache->page_count)
				* ((1 * 1024 * 1024) / B_PAGE_SIZE));
	}

	cache->Unlock();

	if (status == B_OK) {
		// TODO: this probably deserves a smarter solution, e.g. probably
		// trigger prefetch somewhere else.

		// Prefetch at most 10MB starting from "offset", but only if the cache
		// doesn't already contain more pages than the prefetch size.
		const size_t prefetch = min_c(size, 10LL * 1024 * 1024);
		if (cache->page_count < (prefetch / B_PAGE_SIZE))
			cache_prefetch_vnode(vnode, offset, prefetch);
	}

	if (status != B_OK)
		return status;

	area->cache_type = CACHE_TYPE_VNODE;
	return area->id;
}


area_id
vm_map_file(team_id aid, const char* name, void** address, uint32 addressSpec,
	addr_t size, uint32 protection, uint32 mapping, bool unmapAddressRange,
	int fd, off_t offset)
{
	return _vm_map_file(aid, name, address, addressSpec, size, protection,
		mapping, unmapAddressRange, fd, offset, true);
}


VMCache*
vm_area_get_locked_cache(VMArea* area)
{
	rw_lock_read_lock(&gAreaCacheLock);

	while (true) {
		VMCache* cache = area->cache;

		if (!cache->SwitchFromReadLock(&gAreaCacheLock)) {
			// cache has been deleted
			rw_lock_read_lock(&gAreaCacheLock);
			continue;
		}

		rw_lock_read_lock(&gAreaCacheLock);

		if (cache == area->cache) {
			cache->AcquireRefLocked();
			rw_lock_read_unlock(&gAreaCacheLock);
			return cache;
		}

		// the cache changed in the meantime
		cache->Unlock();
	}
}


/*!	Tells \a count about the memory every RAM cache that areas map
	directly has committed: once with the team of its oldest area (its
	owner, which may be the kernel) and \a cloner -1, then once for every
	other team with an area of it. With \a ramOnly, only caches that can't
	be swapped out are counted. Only takes locks that are never held
	while waiting for memory, so it can be used when memory runs out.
	\a count must not block.
*/
void
vm_count_committed_memory(bool ramOnly,
	void (*count)(team_id owner, team_id cloner, off_t committed, void* data),
	void* data)
{
	VMAreas::ReadLock();
	rw_lock_read_lock(&gAreaCacheLock);

	VMAreasTree::Iterator it = VMAreas::GetIterator();
	while (VMArea* area = it.Next()) {
		// New areas go to the head of the cache's area list.
		// (The guarded heap inserts its areas here before setting the cache.)
		VMCache* cache = area->cache;
		if (cache == NULL || cache->type != CACHE_TYPE_RAM
			|| cache->areas.Last() != area) {
			continue;
		}
#if ENABLE_SWAP_SUPPORT
		if (ramOnly && dynamic_cast<VMAnonymousCache*>(cache) != NULL)
			continue;
#endif

		const team_id owner = area->address_space->ID();
		const off_t committed = cache->Commitment();
		count(owner, -1, committed, data);

		// Areas join and leave the list with gAreaCacheLock held for
		// writing (VMCache::InsertAreaLocked(), RemoveArea()).
		// shortcut: teams past the first few that share a cache aren't told.
		team_id seen[8];
		int32 seenCount = 0;
		for (VMArea* clone = cache->areas.First(); clone != area;
				clone = cache->areas.GetNext(clone)) {
			const team_id team = clone->address_space->ID();
			bool known = team == owner;
			for (int32 i = 0; i < seenCount && !known; i++)
				known = seen[i] == team;
			if (known)
				continue;
			if (seenCount == B_COUNT_OF(seen))
				break;
			seen[seenCount++] = team;
			count(owner, team, committed, data);
		}
	}

	rw_lock_read_unlock(&gAreaCacheLock);
	VMAreas::ReadUnlock();
}


void
vm_area_put_locked_cache(VMCache* cache)
{
	cache->ReleaseRefAndUnlock();
}


/*!	\param shareSource If \c true, the source area is marked B_SHARED_AREA: a
		team that is fork()ed from its team shares the area instead of getting
		a copy.
*/
static area_id
clone_area_etc(team_id team, const char* name, void** address,
	uint32 addressSpec, uint32 protection, uint32 mapping, area_id sourceID,
	bool kernel, bool shareSource)
{
	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	protection |= B_SHARED_AREA;

	// Lock both address spaces.
	MultiAddressSpaceLocker locker;
	VMAddressSpace* sourceAddressSpace;
	status = locker.AddArea(sourceID, false, &sourceAddressSpace);
	if (status != B_OK)
		return status;

	// We set B_SHARED_AREA on the source area below, which needs a write lock.
	// The flag has no effect on areas of the kernel, so don't lock out everyone
	// else there.
	const bool markSource = shareSource
		&& sourceAddressSpace != VMAddressSpace::Kernel();
	if (markSource) {
		status = locker.AddTeam(sourceAddressSpace->ID(), true);
		if (status != B_OK)
			return status;
	}

	VMAddressSpace* targetAddressSpace;
	status = locker.AddTeam(team, true, &targetAddressSpace);
	if (status != B_OK)
		return status;

	status = locker.Lock();
	if (status != B_OK)
		return status;

	VMArea* sourceArea = lookup_area(sourceAddressSpace, sourceID);
	if (sourceArea == NULL)
		return B_BAD_VALUE;

	if (!kernel && (sourceArea->protection & B_KERNEL_AREA) != 0)
		return B_NOT_ALLOWED;

	AreaCacheLocker cacheLocker(sourceArea);
	VMCache* cache = cacheLocker.Get();

	int protectionMax = sourceArea->protection_max;
	if (!kernel && sourceAddressSpace != targetAddressSpace) {
		if ((sourceArea->protection & B_CLONEABLE_AREA) == 0) {
#if KDEBUG
			Team* team = thread_get_current_thread()->team;
			dprintf("team \"%s\" (%" B_PRId32 ") attempted to clone area \"%s\" (%"
				B_PRId32 ")!\n", team->Name(), team->id, sourceArea->name, sourceID);
#endif
			return B_NOT_ALLOWED;
		}

		if (protectionMax == 0)
			protectionMax = B_USER_PROTECTION;
		if ((sourceArea->protection & (B_WRITE_AREA | B_KERNEL_WRITE_AREA)) == 0)
			protectionMax &= ~B_WRITE_AREA;
	}

	// This goes for the team's own areas, too: the maximum protection of a
	// file mapping depends on how the file was opened, and that of a clone on
	// what its owner allowed.
	if (!kernel && protectionMax != 0
		&& ((protection & B_USER_PROTECTION) & ~protectionMax) != 0) {
#if KDEBUG
		Team* team = thread_get_current_thread()->team;
		dprintf("team \"%s\" (%" B_PRId32 ") attempted to clone area \"%s\" (%"
			B_PRId32 ") with extra permissions (0x%x)!\n", team->Name(), team->id,
			sourceArea->name, sourceID, protection);
#endif
		return B_NOT_ALLOWED;
	}

	if (sourceArea->cache_type == CACHE_TYPE_NULL)
		return B_NOT_ALLOWED;

	uint32 mappingFlags = 0;
	if (mapping != REGION_PRIVATE_MAP)
		mappingFlags |= CREATE_AREA_DONT_COMMIT_MEMORY;

	virtual_address_restrictions addressRestrictions = {};
	VMArea* newArea;
	addressRestrictions.address = *address;
	addressRestrictions.address_specification = addressSpec;
	status = vm_map_cache(targetAddressSpace, cache,
		sourceArea->cache_offset, name, sourceArea->Size(),
		sourceArea->wiring, protection, protectionMax,
		mapping, mappingFlags, &addressRestrictions,
		kernel, &newArea, address);
	if (status < B_OK)
		return status;

	// Mark the source area as shared, so that we don't get problems with
	// copy-on-write. This must not happen if the cloning failed: fork() would
	// no longer copy the area, but share it with the child.
	if (markSource)
		sourceArea->protection |= B_SHARED_AREA;

	if (mapping != REGION_PRIVATE_MAP) {
		// If the mapping is REGION_PRIVATE_MAP, vm_map_cache() needed to
		// create a new cache, and has therefore already acquired a reference
		// to the source cache - but otherwise it has no idea that we need one.
		cache->AcquireRefLocked();
	}

	if (newArea->wiring == B_FULL_LOCK || newArea->wiring == B_CONTIGUOUS) {
		// we need to map in everything at this point
		if (sourceArea->cache_type == CACHE_TYPE_DEVICE) {
			// we don't have actual pages to map but a physical area
			uint32 memoryType = sourceArea->MemoryType();
			newArea->SetMemoryType(sourceArea->MemoryType());

			VMTranslationMap* map
				= sourceArea->address_space->TranslationMap();
			map->Lock();

			phys_addr_t physicalAddress;
			uint32 oldProtection;
			map->Query(sourceArea->Base(), &physicalAddress, &oldProtection);

			map->Unlock();

			map = targetAddressSpace->TranslationMap();
			size_t reservePages = map->MaxPagesNeededToMap(newArea->Base(),
				newArea->Base() + (newArea->Size() - 1));

			vm_page_reservation reservation;
			vm_page_reserve_pages(&reservation, reservePages,
				targetAddressSpace == VMAddressSpace::Kernel()
					? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);
			map->Lock();

			for (addr_t offset = 0; offset < newArea->Size();
					offset += B_PAGE_SIZE) {
				map->Map(newArea->Base() + offset, physicalAddress + offset,
					protection, newArea->MemoryType(), &reservation);
			}

			map->Unlock();
			vm_page_unreserve_pages(&reservation);

			if (memoryType != 0) {
				status = arch_vm_set_memory_type(newArea, physicalAddress,
					memoryType, NULL);

				// Resetting the same memory type on the same physical memory
				// should always succeed.
				ASSERT_ALWAYS(status == B_OK);
			}
		} else {
			VMTranslationMap* map = targetAddressSpace->TranslationMap();
			size_t reservePages = map->MaxPagesNeededToMap(
				newArea->Base(), newArea->Base() + (newArea->Size() - 1));
			vm_page_reservation reservation;
			vm_page_reserve_pages(&reservation, reservePages,
				targetAddressSpace == VMAddressSpace::Kernel()
					? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);

			// map in all pages from source
			for (VMCachePagesTree::Iterator it = cache->pages.GetIterator();
					vm_page* page  = it.Next();) {
				if (!page->busy) {
					DEBUG_PAGE_ACCESS_START(page);
					map_page(newArea, page,
						newArea->Base() + ((page->cache_offset << PAGE_SHIFT)
							- newArea->cache_offset),
						protection, &reservation);
					DEBUG_PAGE_ACCESS_END(page);
				}
			}
			// TODO: B_FULL_LOCK means that all pages are locked. We are not
			// ensuring that!

			vm_page_unreserve_pages(&reservation);
		}
	}

	newArea->cache_type = sourceArea->cache_type;
	return newArea->id;
}


area_id
vm_clone_area(team_id team, const char* name, void** address,
	uint32 addressSpec, uint32 protection, uint32 mapping, area_id sourceID,
	bool kernel)
{
	return clone_area_etc(team, name, address, addressSpec, protection, mapping,
		sourceID, kernel, true);
}


/*!	Clones an area of a debugged team for its debugger. Unlike
	vm_clone_area(), this doesn't change the source area, so that the team
	continues to behave the same: fork() still copies the area. The clone
	shows the memory of the team, not that of the child.
*/
area_id
vm_clone_area_for_debugger(team_id team, const char* name, void** address,
	uint32 addressSpec, uint32 protection, area_id sourceID)
{
	return clone_area_etc(team, name, address, addressSpec, protection,
		REGION_NO_PRIVATE_MAP, sourceID, true, false);
}


/*!	Changes all clones of an area (but not the area itself) to use a different cache
	(and thus no longer be clones of this area.)

	The target cache must be locked.
*/
status_t
vm_change_cache_of_clones(area_id areaId, struct VMCache* toCache)
{
	AddressSpaceReadLocker addressSpaceLocker;
	VMArea* fromArea;
	status_t status = addressSpaceLocker.SetFromArea(areaId, fromArea);
	if (status != B_OK)
		return status;

	VMCache* cache = vm_area_get_locked_cache(fromArea);
	addressSpaceLocker.Unlock();

	VMCacheChainLocker cacheChainLocker(cache);
	cacheChainLocker.LockAllSourceCaches();

	VMArea* area = NULL;
	int32 releaseStoreRefs = 0;
	while (true) {
		if (area == NULL)
			area = cache->areas.First();
		else
			area = cache->areas.GetNext(area);

		if (area == NULL)
			break;
		if (area == fromArea)
			continue;
		ASSERT(!area->IsWired());

		unmap_pages(area, area->Base(), area->Size());

		rw_lock_write_lock(&gAreaCacheLock);

		// We have to do this manually, because RemoveArea() expects
		// to be called unlocked, so it can call ReleaseStoreRef().
		cache->areas.Remove(area);

		area->cache = toCache;
		area->cache_type = cache->type;
		toCache->InsertAreaLocked(area);
		toCache->AcquireRefLocked();

		rw_lock_write_unlock(&gAreaCacheLock);

		cache->ReleaseRefLocked();
		releaseStoreRefs++;

		// We removed this area, so restart iteration.
		area = NULL;
	}

	// Release the store references after dropping the lock.
	cacheChainLocker.Unlock(cache);
	cache->Unlock();
	while (releaseStoreRefs > 0) {
		cache->ReleaseStoreRef();
		releaseStoreRefs--;
	}

	// Release the reference kept when unlocking the chain.
	cache->ReleaseRef();

	return B_OK;
}


/*!	Changes all clones of an area (but not the area itself) to be null areas.
*/
status_t
vm_change_clones_to_null_areas(area_id areaId)
{
	VMCache* cache;
	status_t status = VMCacheFactory::CreateNullCache(VM_PRIORITY_SYSTEM, cache);
	if (status != B_OK)
		return status;

	cache->Lock();
	cache->temporary = 1;
	cache->virtual_end = SSIZE_MAX;

	status = vm_change_cache_of_clones(areaId, cache);

	cache->ReleaseRefAndUnlock();
	return status;
}


/*!	Deletes the specified area of the given address space.

	The address space must be write-locked.
	The caller must ensure that the area does not have any wired ranges.

	\param addressSpace The address space containing the area.
	\param area The area to be deleted.
	\param deletingAddressSpace \c true, if the address space is in the process
		of being deleted.
	\param alreadyRemoved \c true, if the area was already removed from the global
		areas map (and thus had its ID deallocated.)
*/
static void
delete_area(VMAddressSpace* addressSpace, VMArea* area,
	bool deletingAddressSpace, bool alreadyRemoved)
{
	ASSERT(!area->IsWired());

	if (area->id >= 0 && !alreadyRemoved)
		VMAreas::Remove(area);

	// At this point the area is removed from the global hash table, but
	// still exists in the area list.

	// Unmap the virtual address space the area occupied.
	{
		// We need to lock the complete cache chain.
		VMCache* topCache = vm_area_get_locked_cache(area);
		VMCacheChainLocker cacheChainLocker(topCache);
		cacheChainLocker.LockAllSourceCaches();

		// If the area's top cache is a temporary cache and the area is the only
		// one referencing it (besides us currently holding a second reference),
		// the unmapping code doesn't need to care about preserving the accessed
		// and dirty flags of the top cache page mappings.
		bool ignoreTopCachePageFlags
			= topCache->temporary && topCache->RefCount() == 2;

		area->address_space->TranslationMap()->UnmapArea(area,
			deletingAddressSpace, ignoreTopCachePageFlags);
	}

	// The address space is deleted as a whole otherwise, with all its tables.
	if (!deletingAddressSpace)
		free_unused_paging_structures(area, area->Base(), area->Size());

	if (!area->cache->temporary) {
		// UnmapArea() has moved the area's modified flags to its pages, so
		// write back only the area's range, and only the pages marked
		// modified. Pages still mapped elsewhere are written when those
		// mappings go, or by the page writer. Asking every mapping of every
		// page of the whole cache made each unmap cost O(pages * mappings).
		VMCache* cache = area->cache;
		cache->Lock();
		vm_page_write_modified_page_range(cache,
			area->cache_offset >> PAGE_SHIFT,
			(area->cache_offset + area->Size() + B_PAGE_SIZE - 1) >> PAGE_SHIFT,
			true);
		cache->Unlock();
	}

	uint32 allocationFlags = addressSpace == VMAddressSpace::Kernel()
		? HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE : 0;

	arch_vm_unset_memory_type(area);
	addressSpace->RemoveArea(area, allocationFlags);

	area->cache->RemoveArea(area);
	area->cache->ReleaseRef();

	addressSpace->DeleteArea(area, allocationFlags);
}


status_t
vm_delete_area(team_id team, area_id id, bool kernel)
{
	TRACE(("vm_delete_area(team = 0x%" B_PRIx32 ", area = 0x%" B_PRIx32 ")\n",
		team, id));

	// lock the address space and make sure the area isn't wired
	AddressSpaceWriteLocker locker;
	VMArea* area;
	AreaCacheLocker cacheLocker;

	do {
		status_t status = locker.SetFromArea(team, id, area);
		if (status != B_OK)
			return status;

		cacheLocker.SetTo(area);
	} while (wait_if_area_is_wired(area, &locker, &cacheLocker));

	cacheLocker.Unlock();

	if (!kernel && (area->protection & B_KERNEL_AREA) != 0)
		return B_NOT_ALLOWED;

	delete_area(locker.AddressSpace(), area, false);
	return B_OK;
}


/*!	Creates a new cache on top of given cache, moves all areas from
	the old cache to the new one, and changes the protection of all affected
	areas' pages to read-only. If requested, wired pages are moved up to the
	new cache and copies are added to the old cache in their place.
	Preconditions:
	- The given cache must be locked.
	- All of the cache's areas' address spaces must be read locked.
	- Either the cache must not have any wired ranges or a page reservation for
	  all wired pages must be provided, so they can be copied.

	\param lowerCache The cache on top of which a new cache shall be created.
	\param wiredPagesReservation If \c NULL there must not be any wired pages
		in \a lowerCache. Otherwise as many pages must be reserved as the cache
		has wired page. The wired pages are copied in this case.
*/
static status_t
vm_copy_on_write_area(VMCache* lowerCache,
	vm_page_reservation* wiredPagesReservation)
{
	TRACE(("vm_copy_on_write_area(cache = %p)\n", lowerCache));

	// We need to separate the cache from its areas. The cache goes one level
	// deeper and we create a new cache inbetween.

	// create an anonymous cache
	VMCache* upperCache;
	status_t status = VMCacheFactory::CreateAnonymousCache(upperCache,
		lowerCache->CanOvercommit(), 0,
		lowerCache->GuardSize() / B_PAGE_SIZE,
		dynamic_cast<VMAnonymousNoSwapCache*>(lowerCache) == NULL,
		VM_PRIORITY_USER);
	if (status != B_OK)
		return status;

	upperCache->Lock();

	upperCache->temporary = 1;
	upperCache->virtual_base = lowerCache->virtual_base;
	upperCache->virtual_end = lowerCache->virtual_end;

	// Shrink the lower cache's commitment (if possible) and steal the remainder;
	// and increase the upper cache's commitment to the lower cache's old commitment.
	const off_t lowerOldCommitment = lowerCache->Commitment(),
		lowerNewCommitment = (lowerCache->page_count * B_PAGE_SIZE);
	if (lowerNewCommitment < lowerOldCommitment) {
		upperCache->TakeCommitmentFrom(lowerCache,
			lowerOldCommitment - lowerNewCommitment);
	}
	status = upperCache->Commit(lowerOldCommitment, VM_PRIORITY_USER);
	if (status != B_OK) {
		lowerCache->TakeCommitmentFrom(upperCache, upperCache->Commitment());
		upperCache->ReleaseRefAndUnlock();
		return status;
	}

	// transfer the lower cache areas to the upper cache
	rw_lock_write_lock(&gAreaCacheLock);
	upperCache->TakeAreasFrom(lowerCache);
	rw_lock_write_unlock(&gAreaCacheLock);

	lowerCache->AddConsumer(upperCache);

	// We now need to remap all pages from all of the cache's areas read-only,
	// so that a copy will be created on next write access. If there are wired
	// pages, we keep their protection, move them to the upper cache and create
	// copies for the lower cache.
	if (wiredPagesReservation != NULL) {
		// We need to handle wired pages -- iterate through the cache's pages.
		for (VMCachePagesTree::Iterator it = lowerCache->pages.GetIterator();
				vm_page* page = it.Next();) {
			if (page->WiredCount() > 0) {
				// allocate a new page and copy the wired one
				vm_page* copiedPage = vm_page_allocate_page(
					wiredPagesReservation, PAGE_STATE_ACTIVE);

				vm_memcpy_physical_page(
					copiedPage->physical_page_number * B_PAGE_SIZE,
					page->physical_page_number * B_PAGE_SIZE);

				// move the wired page to the upper cache (note: removing is OK
				// with the SplayTree iterator) and insert the copy
				upperCache->MovePage(page);
				lowerCache->InsertPage(copiedPage,
					page->cache_offset * B_PAGE_SIZE);

				DEBUG_PAGE_ACCESS_END(copiedPage);
			} else {
				// Change the protection of this page in all areas.
				for (VMArea* tempArea = upperCache->areas.First(); tempArea != NULL;
						tempArea = upperCache->areas.GetNext(tempArea)) {
					if (!is_page_in_area(tempArea, page))
						continue;

					// The area must be readable in the same way it was
					// previously writable.
					addr_t address = virtual_page_address(tempArea, page);
					uint32 protection = 0;
					uint32 pageProtection = get_area_page_protection(tempArea, address);
					if ((pageProtection & B_KERNEL_READ_AREA) != 0)
						protection |= B_KERNEL_READ_AREA;
					if ((pageProtection & B_READ_AREA) != 0)
						protection |= B_READ_AREA;

					VMTranslationMap* map
						= tempArea->address_space->TranslationMap();
					map->Lock();
					map->ProtectPage(tempArea, address, protection);
					map->Unlock();
				}
			}
		}
	} else {
		ASSERT(lowerCache->WiredPagesCount() == 0);

		// just change the protection of all areas
		for (VMArea* tempArea = upperCache->areas.First(); tempArea != NULL;
				tempArea = upperCache->areas.GetNext(tempArea)) {
			if (tempArea->page_protections != NULL) {
				// Change the protection of all pages in this area.
				VMTranslationMap* map = tempArea->address_space->TranslationMap();
				map->Lock();
				for (VMCachePagesTree::Iterator it = lowerCache->pages.GetIterator();
					vm_page* page = it.Next();) {
					if (!is_page_in_area(tempArea, page))
						continue;

					// The area must be readable in the same way it was
					// previously writable.
					addr_t address = virtual_page_address(tempArea, page);
					uint32 protection = 0;
					uint32 pageProtection = get_area_page_protection(tempArea, address);
					if ((pageProtection & B_KERNEL_READ_AREA) != 0)
						protection |= B_KERNEL_READ_AREA;
					if ((pageProtection & B_READ_AREA) != 0)
						protection |= B_READ_AREA;

					map->ProtectPage(tempArea, address, protection);
				}
				map->Unlock();
				continue;
			}
			// The area must be readable in the same way it was previously
			// writable.
			uint32 protection = 0;
			if ((tempArea->protection & B_KERNEL_READ_AREA) != 0)
				protection |= B_KERNEL_READ_AREA;
			if ((tempArea->protection & B_READ_AREA) != 0)
				protection |= B_READ_AREA;

			VMTranslationMap* map = tempArea->address_space->TranslationMap();
			map->Lock();
			map->ProtectArea(tempArea, protection);
			map->Unlock();
		}
	}

	vm_area_put_locked_cache(upperCache);

	return B_OK;
}


area_id
vm_copy_area(team_id team, const char* name, void** _address,
	uint32 addressSpec, area_id sourceID)
{
	// Do the locking: target address space, all address spaces associated with
	// the source cache, and the cache itself.
	MultiAddressSpaceLocker locker;
	VMAddressSpace* targetAddressSpace;
	VMCache* cache;
	VMArea* source;
	AreaCacheLocker cacheLocker;
	status_t status;
	bool sharedArea;

	page_num_t wiredPages = 0;
	vm_page_reservation wiredPagesReservation;

	bool restart;
	do {
		restart = false;

		locker.Unset();
		status = locker.AddTeam(team, true, &targetAddressSpace);
		if (status == B_OK) {
			status = locker.AddAreaCacheAndLock(sourceID, false, false, source,
				&cache);
		}
		if (status != B_OK)
			return status;

		cacheLocker.SetTo(cache, true);	// already locked

		sharedArea = (source->protection & B_SHARED_AREA) != 0;

		page_num_t oldWiredPages = wiredPages;
		wiredPages = 0;

		// If the source area isn't shared, count the number of wired pages in
		// the cache and reserve as many pages.
		if (!sharedArea) {
			wiredPages = cache->WiredPagesCount();

			if (wiredPages > oldWiredPages) {
				cacheLocker.Unlock();
				locker.Unlock();

				if (oldWiredPages > 0)
					vm_page_unreserve_pages(&wiredPagesReservation);

				vm_page_reserve_pages(&wiredPagesReservation, wiredPages,
					VM_PRIORITY_USER);

				restart = true;
			}
		} else if (oldWiredPages > 0)
			vm_page_unreserve_pages(&wiredPagesReservation);
	} while (restart);

	// unreserve pages later
	CObjectDeleter<vm_page_reservation, void, vm_page_unreserve_pages>
		pagesUnreserver(wiredPages > 0 ? &wiredPagesReservation : NULL);

	bool writableCopy
		= (source->protection & (B_KERNEL_WRITE_AREA | B_WRITE_AREA)) != 0;
	VMAreaPageProtections* targetPageProtections = NULL;

	if (source->page_protections != NULL) {
		status_t error = source->page_protections->Clone(&targetPageProtections,
			(source->address_space == VMAddressSpace::Kernel()
					|| targetAddressSpace == VMAddressSpace::Kernel())
				? HEAP_DONT_LOCK_KERNEL_SPACE : 0);
		if (error != B_OK)
			return error;

		if (targetPageProtections->AnyPageHas(source->Base(), source->Size(),
				B_WRITE_AREA)) {
			writableCopy = true;
		}
	}

	if (addressSpec == B_CLONE_ADDRESS) {
		addressSpec = B_EXACT_ADDRESS;
		*_address = (void*)source->Base();
	}

	// First, create a cache on top of the source area, respectively use the
	// existing one, if this is a shared area.

	VMArea* target;
	virtual_address_restrictions addressRestrictions = {};
	addressRestrictions.address = *_address;
	addressRestrictions.address_specification = addressSpec;
	status = vm_map_cache(targetAddressSpace, cache, source->cache_offset,
		name, source->Size(), source->wiring, source->protection,
		source->protection_max,
		sharedArea ? REGION_NO_PRIVATE_MAP : REGION_PRIVATE_MAP,
		(!sharedArea && writableCopy) ? 0 : CREATE_AREA_DONT_COMMIT_MEMORY,
		&addressRestrictions, true, &target, _address);
	if (status < B_OK) {
		VMAreaPageProtections::Delete(targetPageProtections,
			HEAP_DONT_LOCK_KERNEL_SPACE);
		return status;
	}

	if (targetPageProtections != NULL) {
		targetPageProtections->Relocate(source->Base(), target->Base());
		target->page_protections = targetPageProtections;

		if (!sharedArea) {
			// Shrink the commitment (this should never fail).
			AreaCacheLocker locker(target);
			const size_t newPageCommitment = compute_area_page_commitment(target);
			target->cache->Commit(newPageCommitment * B_PAGE_SIZE, VM_PRIORITY_USER);
		}
	}

	if (sharedArea) {
		// The new area uses the old area's cache, but vm_map_cache()
		// hasn't acquired a ref. So we have to do that now.
		cache->AcquireRefLocked();
	}

	// If the source area is writable, we need to move it one layer up as well.
	if (!sharedArea && writableCopy) {
		status_t status = vm_copy_on_write_area(cache,
			wiredPages > 0 ? &wiredPagesReservation : NULL);
		if (status != B_OK) {
			cacheLocker.Unlock();
			delete_area(targetAddressSpace, target, false);
			return status;
		}
	}

	// we return the ID of the newly created area
	return target->id;
}


status_t
vm_set_area_protection(area_id areaID, uint32 newProtection,
	bool kernel)
{
	TRACE(("vm_set_area_protection(team = %#" B_PRIx32 ", area = %#" B_PRIx32
		", protection = %#" B_PRIx32 ")\n", team_get_current_team_id(), areaID, newProtection));

	const uint32 nonPageProtectionMask = B_OVERCOMMITTING_AREA | B_SHARED_AREA | B_KERNEL_AREA;
	bool becomesWritable
		= (newProtection & (B_WRITE_AREA | B_KERNEL_WRITE_AREA)) != 0;

	// lock address spaces and cache
	MultiAddressSpaceLocker locker;
	VMCache* cache;
	VMArea* area;
	AreaCacheLocker cacheLocker;
	status_t status;
	team_id areaTeam;
	bool isWritable;

	bool restart;
	do {
		restart = false;

		locker.Unset();
		status = locker.AddAreaCacheAndLock(areaID, true, false, area, &cache);
		if (status != B_OK)
			return status;

		cacheLocker.SetTo(cache, true);	// already locked

		areaTeam = area->address_space->ID();
		status = check_protection(areaTeam, &newProtection);
		if (status != B_OK)
			return status;

		// enforce restrictions
		if (!kernel && (area->address_space == VMAddressSpace::Kernel()
				|| (area->protection & B_KERNEL_AREA) != 0)) {
#if KDEBUG
			dprintf("vm_set_area_protection: team %" B_PRId32 " tried to "
				"set protection %#" B_PRIx32 " on kernel area %" B_PRId32
				" (%s)\n", team_get_current_team_id(), newProtection,
				areaID, area->name);
#endif
			return B_NOT_ALLOWED;
		}
		if (!kernel && area->protection_max != 0
			&& (newProtection & area->protection_max)
				!= (newProtection & B_USER_PROTECTION)) {
#if KDEBUG
			dprintf("vm_set_area_protection: team %" B_PRId32 " tried to "
				"set protection %#" B_PRIx32 " (max %#" B_PRIx32 ") on area "
				"%" B_PRId32 " (%s)\n", team_get_current_team_id(), newProtection,
				area->protection_max, areaID, area->name);
#endif
			return B_NOT_ALLOWED;
		}
		if (!kernel && area->address_space->ID() != VMAddressSpace::CurrentID()) {
			// unless you're the kernel, you're only allowed to set
			// the protection of your own areas
			return B_NOT_ALLOWED;
		}

		// keep non-page-protection area flags
		newProtection &= ~nonPageProtectionMask;
		newProtection |= area->protection & nonPageProtectionMask;
		if (area->protection == newProtection)
			return B_OK;

		isWritable
			= (area->protection & (B_WRITE_AREA | B_KERNEL_WRITE_AREA)) != 0;

		// Make sure the area (respectively, if we're going to call
		// vm_copy_on_write_area(), all areas of the cache) doesn't have any
		// wired ranges.
		if (!isWritable && becomesWritable && !cache->consumers.IsEmpty()) {
			for (VMArea* otherArea = cache->areas.First(); otherArea != NULL;
					otherArea = cache->areas.GetNext(otherArea)) {
				if (wait_if_area_is_wired(otherArea, &locker, &cacheLocker)) {
					restart = true;
					break;
				}
			}
		} else {
			if (wait_if_area_is_wired(area, &locker, &cacheLocker))
				restart = true;
		}
	} while (restart);

	if (area->page_protections != NULL) {
		// Get rid of the per-page protections.
		VMAreaPageProtections::Delete(area->page_protections,
			area_page_protections_allocation_flags(area));
		area->page_protections = NULL;

		// Assume the existing protections don't match the new ones.
		isWritable = !becomesWritable;
	}

	bool changePageProtection = true;
	bool changeTopCachePagesOnly = false;
	bool keepLowerCachePagesReadOnly = false;

	if (isWritable && !becomesWritable) {
		// writable -> !writable

		if (cache->source != NULL && cache->temporary) {
			if (cache->CountWritableAreas(area) == 0) {
				// Since this cache now lives from the pages in its source cache,
				// we can change the cache's commitment to take only those pages
				// into account that really are in this cache.

				status = cache->Commit(cache->page_count * B_PAGE_SIZE,
					areaTeam == VMAddressSpace::KernelID()
						? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);

				// TODO: we may be able to join with our source cache, if
				// count == 0
			}
		}

		// If only the writability changes, we can just remap the pages of the
		// top cache, since the pages of lower caches are mapped read-only
		// anyway. That's advantageous only, if the number of pages in the cache
		// is significantly smaller than the number of pages in the area,
		// though.
		if (newProtection
				== (area->protection & ~(B_WRITE_AREA | B_KERNEL_WRITE_AREA))
			&& cache->page_count * 2 < area->Size() / B_PAGE_SIZE) {
			changeTopCachePagesOnly = true;
		}
	} else if (!isWritable && becomesWritable) {
		// !writable -> writable

		if (!cache->consumers.IsEmpty()) {
			// There are consumers -- we have to insert a new cache. Fortunately
			// vm_copy_on_write_area() does everything that's needed.
			changePageProtection = false;
			status = vm_copy_on_write_area(cache, NULL);
		} else {
			// No consumers, so we don't need to insert a new one.
			if (cache->temporary) {
				// the cache's commitment must contain all possible pages
				status = cache->Commit(cache->virtual_end - cache->virtual_base,
					areaTeam == VMAddressSpace::KernelID()
						? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);
			}

			if (status == B_OK && cache->source != NULL) {
				// There's a source cache, hence we can't just change all pages'
				// protection or we might allow writing into pages belonging to
				// a lower cache.
				changeTopCachePagesOnly = true;
			}
		}
	} else if (becomesWritable && cache->source != NULL) {
		// writable -> writable: The pages of lower caches are mapped read-only
		// and must stay so, so that writing them faults and copies them into
		// this cache instead of modifying the source (copy-on-write).
		keepLowerCachePagesReadOnly = true;
	} else {
		// we don't have anything special to do in all other cases
	}

	if (status == B_OK) {
		// remap existing pages in this cache
		if (changePageProtection) {
			VMTranslationMap* map = area->address_space->TranslationMap();
			map->Lock();

			if (keepLowerCachePagesReadOnly) {
				// Apply the other protection changes to all pages, then make
				// the top cache's pages writable below.
				map->ProtectArea(area,
					newProtection & ~(B_WRITE_AREA | B_KERNEL_WRITE_AREA));
			}

			if (changeTopCachePagesOnly || keepLowerCachePagesReadOnly) {
				page_num_t firstPageOffset = area->cache_offset / B_PAGE_SIZE;
				page_num_t lastPageOffset
					= firstPageOffset + area->Size() / B_PAGE_SIZE;
				for (VMCachePagesTree::Iterator it = cache->pages.GetIterator();
						vm_page* page = it.Next();) {
					if (page->cache_offset >= firstPageOffset
						&& page->cache_offset <= lastPageOffset) {
						addr_t address = virtual_page_address(area, page);
						map->ProtectPage(area, address, newProtection);
					}
				}
			} else
				map->ProtectArea(area, newProtection);

			map->Unlock();
		}

		area->protection = newProtection;
	}

	return status;
}


status_t
vm_get_page_mapping(team_id team, addr_t vaddr, phys_addr_t* paddr)
{
	VMAddressSpace* addressSpace = VMAddressSpace::Get(team);
	if (addressSpace == NULL)
		return B_BAD_TEAM_ID;

	VMTranslationMap* map = addressSpace->TranslationMap();

	map->Lock();
	uint32 dummyFlags;
	status_t status = map->Query(vaddr, paddr, &dummyFlags);
	map->Unlock();

	addressSpace->Put();
	return status;
}


/*!	The page's cache must be locked.
*/
bool
vm_test_map_modification(vm_page* page)
{
	if (page->modified)
		return true;

	vm_page_mappings::Iterator iterator = page->mappings.GetIterator();
	vm_page_mapping* mapping;
	while ((mapping = iterator.Next()) != NULL) {
		VMArea* area = mapping->area;
		VMTranslationMap* map = area->address_space->TranslationMap();

		phys_addr_t physicalAddress;
		uint32 flags;
		map->Lock();
		map->Query(virtual_page_address(area, page), &physicalAddress, &flags);
		map->Unlock();

		if ((flags & PAGE_MODIFIED) != 0)
			return true;
	}

	return false;
}


/*!	The page's cache must be locked.
*/
void
vm_clear_map_flags(vm_page* page, uint32 flags)
{
	if ((flags & PAGE_ACCESSED) != 0)
		page->accessed = false;
	if ((flags & PAGE_MODIFIED) != 0)
		page->modified = false;

	vm_page_mappings::Iterator iterator = page->mappings.GetIterator();
	vm_page_mapping* mapping;
	while ((mapping = iterator.Next()) != NULL) {
		VMArea* area = mapping->area;
		VMTranslationMap* map = area->address_space->TranslationMap();

		map->Lock();
		map->ClearFlags(virtual_page_address(area, page), flags);
		map->Unlock();
	}
}


/*!	Removes all mappings from a page.
	After you've called this function, the page is unmapped from memory and
	the page's \c accessed and \c modified flags have been updated according
	to the state of the mappings.
	The page's cache must be locked.
*/
void
vm_remove_all_page_mappings(vm_page* page)
{
	while (vm_page_mapping* mapping = page->mappings.Head()) {
		VMArea* area = mapping->area;
		VMTranslationMap* map = area->address_space->TranslationMap();
		addr_t address = virtual_page_address(area, page);
		map->UnmapPage(area, address, false);
	}
}


int32
vm_clear_page_mapping_accessed_flags(struct vm_page *page)
{
	int32 count = 0;

	vm_page_mappings::Iterator iterator = page->mappings.GetIterator();
	vm_page_mapping* mapping;
	while ((mapping = iterator.Next()) != NULL) {
		VMArea* area = mapping->area;
		VMTranslationMap* map = area->address_space->TranslationMap();

		bool modified;
		if (map->ClearAccessedAndModified(area,
				virtual_page_address(area, page), false, modified)) {
			count++;
		}

		page->modified |= modified;
	}


	if (page->accessed) {
		count++;
		page->accessed = false;
	}

	return count;
}


/*!	Removes all mappings of a page and/or clears the accessed bits of the
	mappings.
	The function iterates through the page mappings and removes them until
	encountering one that has been accessed. From then on it will continue to
	iterate, but only clear the accessed flag of the mapping. The page's
	\c modified bit will be updated accordingly, the \c accessed bit will be
	cleared.
	\return The number of mapping accessed bits encountered, including the
		\c accessed bit of the page itself. If \c 0 is returned, all mappings
		of the page have been removed.
*/
int32
vm_remove_all_page_mappings_if_unaccessed(struct vm_page *page)
{
	ASSERT(page->WiredCount() == 0);

	if (page->accessed)
		return vm_clear_page_mapping_accessed_flags(page);

	while (vm_page_mapping* mapping = page->mappings.Head()) {
		VMArea* area = mapping->area;
		VMTranslationMap* map = area->address_space->TranslationMap();
		addr_t address = virtual_page_address(area, page);
		bool modified = false;
		if (map->ClearAccessedAndModified(area, address, true, modified)) {
			page->accessed = true;
			page->modified |= modified;
			return vm_clear_page_mapping_accessed_flags(page);
		}
		page->modified |= modified;
	}

	return 0;
}


/*!	Deletes all areas and reserved regions in the given address space.

	The caller must ensure that none of the areas has any wired ranges.

	\param addressSpace The address space.
	\param deletingAddressSpace \c true, if the address space is in the process
		of being deleted.
*/
void
vm_delete_areas(struct VMAddressSpace* addressSpace, bool deletingAddressSpace)
{
	TRACE(("vm_delete_areas: called on address space 0x%" B_PRIx32 "\n",
		addressSpace->ID()));

	addressSpace->WriteLock();

	// remove all reserved areas in this address space
	addressSpace->UnreserveAllAddressRanges(0);

	// remove all areas from the areas map at once (to avoid lock contention)
	VMAreas::WriteLock();
	{
		VMAddressSpace::AreaIterator it = addressSpace->GetAreaIterator();
		while (VMArea* area = it.Next())
			VMAreas::Remove(area);
	}
	VMAreas::WriteUnlock();

	// delete all the areas in this address space
	while (VMArea* area = addressSpace->FirstArea()) {
		ASSERT(!area->IsWired());
		delete_area(addressSpace, area, deletingAddressSpace, true);
	}

	addressSpace->WriteUnlock();
}


static area_id
vm_area_for(addr_t address, bool kernel)
{
	team_id team;
	if (IS_USER_ADDRESS(address)) {
		// we try the user team address space, if any
		team = VMAddressSpace::CurrentID();
		if (team < 0)
			return team;
	} else
		team = VMAddressSpace::KernelID();

	AddressSpaceReadLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	VMArea* area = locker.AddressSpace()->LookupArea(address);
	if (area != NULL) {
		if (!kernel && team == VMAddressSpace::KernelID()
				&& (area->protection & (B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA)) == 0)
			return B_ERROR;

		return area->id;
	}

	return B_ERROR;
}


static void
unreserve_boot_loader_ranges(kernel_args* args)
{
	TRACE(("unreserve_boot_loader_ranges()\n"));

	for (uint32 i = 0; i < args->num_virtual_allocated_ranges; i++) {
		const addr_range& range = args->virtual_allocated_range[i];
		vm_unreserve_address_range(VMAddressSpace::KernelID(),
			(void*)(addr_t)range.start, range.size);
	}
}


static void
reserve_boot_loader_ranges(kernel_args* args)
{
	TRACE(("reserve_boot_loader_ranges()\n"));

	for (uint32 i = 0; i < args->num_virtual_allocated_ranges; i++) {
		const addr_range& range = args->virtual_allocated_range[i];
		void* address = (void*)(addr_t)range.start;

		// If the address is no kernel address, we just skip it. The
		// architecture specific code has to deal with it.
		if (!IS_KERNEL_ADDRESS(address)) {
			dprintf("reserve_boot_loader_ranges(): Skipping range: %p, %"
				B_PRIu64 "\n", address, range.size);
			continue;
		}

		status_t status = vm_reserve_address_range(VMAddressSpace::KernelID(),
			&address, B_EXACT_ADDRESS, range.size, 0);
		if (status < B_OK)
			panic("could not reserve boot loader ranges\n");
	}
}


/*!	The main entrance point to initialize the VM. */
status_t
vm_init(kernel_args* args)
{
	status_t err = 0;

	TRACE(("vm_init: entry\n"));
	err = arch_vm_translation_map_init(args, &sPhysicalPageMapper);
	err = arch_vm_init(args);

	// initialize some globals
	vm_page_init_num_pages(args);

	slab_init(args);
	heap_init(args);

	// initialize the free page list and physical page mapper
	vm_page_init(args);

	// initialize the cache allocators
	vm_cache_init(args);

	{
		status_t error = VMAreas::Init();
		if (error != B_OK)
			panic("vm_init: error initializing areas map\n");
	}

	VMAddressSpace::Init();
	reserve_boot_loader_ranges(args);

#if DEBUG_HEAPS
	heap_init_post_area();
#endif

	// Do any further initialization that the architecture dependant layers may
	// need now
	arch_vm_translation_map_init_post_area(args);
	arch_vm_init_post_area(args);
	vm_page_init_post_area(args);
	slab_init_post_area();

	vm_kernel_args_init_post_area(args);

	void* lastPage = (void*)ROUNDDOWN(~(addr_t)0, B_PAGE_SIZE);
	vm_block_address_range("overflow protection", lastPage, B_PAGE_SIZE);

#if PARANOID_KERNEL_MALLOC
	addr_t blockAddress = 0xcccccccc;
	if (blockAddress < KERNEL_BASE)
		blockAddress |= KERNEL_BASE;
	vm_block_address_range("uninitialized heap memory",
		(void *)ROUNDDOWN(blockAddress, B_PAGE_SIZE), B_PAGE_SIZE * 64);

#if B_HAIKU_64_BIT
	blockAddress = 0xcccccccccccccccc;
	if (blockAddress < KERNEL_BASE)
		blockAddress |= KERNEL_BASE;
	vm_block_address_range("uninitialized heap memory",
		(void *)ROUNDDOWN(blockAddress, B_PAGE_SIZE), B_PAGE_SIZE * 64);
#endif
#endif

#if PARANOID_KERNEL_FREE
	blockAddress = 0xdeadbeef;
	if (blockAddress < KERNEL_BASE)
		blockAddress |= KERNEL_BASE;
	vm_block_address_range("freed heap memory",
		(void *)ROUNDDOWN(blockAddress, B_PAGE_SIZE), B_PAGE_SIZE * 64);

#if B_HAIKU_64_BIT
	blockAddress = 0xdeadbeefdeadbeef;
	if (blockAddress < KERNEL_BASE)
		blockAddress |= KERNEL_BASE;
	vm_block_address_range("freed heap memory",
		(void *)ROUNDDOWN(blockAddress, B_PAGE_SIZE), B_PAGE_SIZE * 64);
#endif
#endif

	create_page_mappings_object_caches();

	vm_debug_init();

	TRACE(("vm_init: exit\n"));

	vm_cache_init_post_heap();

	return err;
}


status_t
vm_init_post_sem(kernel_args* args)
{
	// This frees all unused boot loader resources and makes its space available
	// again
	arch_vm_init_end(args);
	unreserve_boot_loader_ranges(args);

	// fill in all of the semaphores that were not allocated before
	// since we're still single threaded and only the kernel address space
	// exists, it isn't that hard to find all of the ones we need to create

	arch_vm_translation_map_init_post_sem(args);

	slab_init_post_sem();
	heap_init_post_sem();

	return B_OK;
}


status_t
vm_init_post_thread(kernel_args* args)
{
	vm_page_init_post_thread(args);
	slab_init_post_thread();
	deferred_free_init();
	return heap_init_post_thread();
}


status_t
vm_init_post_modules(kernel_args* args)
{
	return arch_vm_init_post_modules(args);
}


void
permit_page_faults()
{
	thread_get_current_thread()->page_faults_allowed++;
}


void
forbid_page_faults()
{
	thread_get_current_thread()->page_faults_allowed--;
}


status_t
vm_page_fault(addr_t address, addr_t faultAddress, bool isWrite, bool isExecute,
	bool isUser, addr_t* newIP)
{
	FTRACE(("vm_page_fault: page fault at 0x%lx, ip 0x%lx\n", address,
		faultAddress));

	TPF(PageFaultStart(address, isWrite, isUser, faultAddress));

	addr_t pageAddress = ROUNDDOWN(address, B_PAGE_SIZE);
	VMAddressSpace* addressSpace = NULL;

	status_t status = B_OK;
	*newIP = 0;
	atomic_add((int32*)&sPageFaults, 1);

	if (IS_KERNEL_ADDRESS(pageAddress)) {
		addressSpace = VMAddressSpace::GetKernel();
	} else if (IS_USER_ADDRESS(pageAddress)) {
		addressSpace = VMAddressSpace::GetCurrent();
		if (addressSpace == NULL) {
			if (!isUser) {
				dprintf("vm_page_fault: kernel thread accessing invalid user "
					"memory!\n");
				status = B_BAD_ADDRESS;
				TPF(PageFaultError(-1,
					VMPageFaultTracing
						::PAGE_FAULT_ERROR_KERNEL_BAD_USER_MEMORY));
			} else {
				// XXX weird state.
				panic("vm_page_fault: non kernel thread accessing user memory "
					"that doesn't exist!\n");
				status = B_BAD_ADDRESS;
			}
		}
	} else {
		// the hit was probably in the 64k DMZ between kernel and user space
		// this keeps a user space thread from passing a buffer that crosses
		// into kernel space
		status = B_BAD_ADDRESS;
		TPF(PageFaultError(-1,
			VMPageFaultTracing::PAGE_FAULT_ERROR_NO_ADDRESS_SPACE));
	}

	if (status == B_OK) {
		const bigtime_t start = system_time();
		status = vm_soft_fault(addressSpace, pageAddress, isWrite, isExecute,
			isUser, NULL);
		if (addressSpace != VMAddressSpace::Kernel()) {
			atomic_add64(&sUserFaultTime, system_time() - start);
			atomic_add64(&sUserFaults, 1);
		}
	}

	if (status < B_OK) {
		if (!isUser) {
			dprintf("vm_page_fault: vm_soft_fault returned error '%s' on fault at "
				"0x%lx, ip 0x%lx, write %d, kernel, exec %d, thread %" B_PRId32 "\n",
				strerror(status), address, faultAddress, isWrite, isExecute,
				thread_get_current_thread_id());

			Thread* thread = thread_get_current_thread();
			if (thread != NULL && thread->fault_handler != 0) {
				// this will cause the arch dependant page fault handler to
				// modify the IP on the interrupt frame or whatever to return
				// to this address
				*newIP = reinterpret_cast<uintptr_t>(thread->fault_handler);
			} else {
				// unhandled page fault in the kernel
				panic("vm_page_fault: unhandled page fault in kernel space at "
					"0x%lx, ip 0x%lx\n", address, faultAddress);
			}
		} else {
			Thread* thread = thread_get_current_thread();

#ifdef TRACE_FAULTS
			VMArea* area = NULL;
			if (addressSpace != NULL) {
				addressSpace->ReadLock();
				area = addressSpace->LookupArea(faultAddress);
			}

			dprintf("vm_page_fault: thread \"%s\" (%" B_PRId32 ") in team "
				"\"%s\" (%" B_PRId32 ") tried to %s address %#lx, ip %#lx "
				"(\"%s\" +%#lx)\n", thread->name, thread->id,
				thread->team->Name(), thread->team->id,
				isWrite ? "write" : (isExecute ? "execute" : "read"), address,
				faultAddress, area ? area->name : "???", faultAddress - (area ?
					area->Base() : 0x0));

			if (addressSpace != NULL)
				addressSpace->ReadUnlock();
#endif

			// If the thread has a signal handler for SIGSEGV, we simply
			// send it the signal. Otherwise we notify the user debugger
			// first.
			struct sigaction action;
			if ((sigaction(SIGSEGV, NULL, &action) == 0
					&& action.sa_handler != SIG_DFL
					&& action.sa_handler != SIG_IGN)
				|| user_debug_exception_occurred(B_SEGMENT_VIOLATION,
					SIGSEGV)) {
				Signal signal(SIGSEGV,
					status == B_PERMISSION_DENIED
						? SEGV_ACCERR : SEGV_MAPERR,
					EFAULT, thread->team->id);
				signal.SetAddress((void*)address);
				send_signal_to_thread_forced(thread, signal);
			}
		}
	}

	if (addressSpace != NULL)
		addressSpace->Put();

	return B_HANDLED_INTERRUPT;
}


struct PageFaultContext {
	AddressSpaceReadLocker	addressSpaceLocker;
	VMCacheChainLocker		cacheChainLocker;

	VMTranslationMap*		map;
	VMCache*				topCache;
	off_t					cacheOffset;
	vm_page_reservation		reservation;
	bool					isWrite;

	// return values
	vm_page*				page;
	bool					restart;
	bool					pageAllocated;
	vm_page*				copiedPage;
		// the page of a lower cache that "page" is a copy of


	PageFaultContext(VMAddressSpace* addressSpace, bool isWrite)
		:
		addressSpaceLocker(addressSpace, true),
		map(addressSpace->TranslationMap()),
		isWrite(isWrite)
	{
	}

	~PageFaultContext()
	{
		UnlockAll();
		vm_page_unreserve_pages(&reservation);
	}

	void Prepare(VMCache* topCache, off_t cacheOffset)
	{
		this->topCache = topCache;
		this->cacheOffset = cacheOffset;
		page = NULL;
		restart = false;
		pageAllocated = false;
		copiedPage = NULL;

		cacheChainLocker.SetTo(topCache);
	}

	void UnlockAll(VMCache* exceptCache = NULL)
	{
		topCache = NULL;
		addressSpaceLocker.Unlock();
		cacheChainLocker.Unlock(exceptCache);
	}
};


/*!	Gets the page that should be mapped into the area.
	Returns an error code other than \c B_OK, if the page couldn't be found or
	paged in. The locking state of the address space and the caches is undefined
	in that case.
	Returns \c B_OK with \c context.restart set to \c true, if the functions
	had to unlock the address space and all caches and is supposed to be called
	again.
	Returns \c B_OK with \c context.restart set to \c false, if the page was
	found. It is returned in \c context.page. The address space will still be
	locked as well as all caches starting from the top cache to at least the
	cache the page lives in.
*/
static status_t
fault_get_page(PageFaultContext& context)
{
	VMCache* cache = context.topCache;
	vm_page* page = NULL;

	while (cache != NULL) {
		// We already hold the lock of the cache at this point.

		page = cache->LookupPage(context.cacheOffset);
		if (page != NULL && page->busy) {
			if (thread_get_current_thread()->page_fault_waits_allowed < 1)
				return B_BUSY;

			// page must be busy -- wait for it to become unbusy
			context.UnlockAll(cache);
			cache->ReleaseRefLocked();
			cache->WaitForPageEvents(page, PAGE_EVENT_NOT_BUSY, false);

			// restart the whole process
			context.restart = true;
			return B_OK;
		}

		if (page != NULL)
			break;

		// The current cache does not contain the page we're looking for.

		// see if the backing store has it
		if (cache->StoreHasPage(context.cacheOffset)) {
			// insert a fresh page and mark it busy -- we're going to read it in
			page = vm_page_allocate_page(&context.reservation,
				PAGE_STATE_ACTIVE | VM_PAGE_ALLOC_BUSY);
			cache->InsertPage(page, context.cacheOffset);
			DEBUG_PAGE_ACCESS_END(page);

			// We need to unlock all caches and the address space while reading
			// the page in. Keep a reference to the cache around.
			cache->AcquireRefLocked();
			context.UnlockAll();

			// read the page in
			generic_io_vec vec;
			vec.base = (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;
			generic_size_t bytesRead = vec.length = B_PAGE_SIZE;

			status_t status = cache->Read(context.cacheOffset, &vec, 1,
				B_PHYSICAL_IO_REQUEST, &bytesRead);

			cache->Lock();
			DEBUG_PAGE_ACCESS_START(page);

			if (page->CacheRef() == NULL) {
				// The area was cut meanwhile and VMCache::Adopt() removed the
				// page from the cache instead of moving it with the others.
				// Free it and retry: the data is in another cache now. The
				// page goes back to our reservation, as we might need to
				// allocate it again.
				page->busy = false;
				cache->FreeRemovedPage(page, &context.reservation);
				cache->ReleaseRefAndUnlock();
				context.restart = true;
				return B_OK;
			}

			if (status < B_OK) {
				// on error remove and free the page
				dprintf("reading page from cache %p returned: %s!\n",
					cache, strerror(status));

				cache->NotifyPageEvents(page, PAGE_EVENT_NOT_BUSY);
				cache->RemovePage(page);
				vm_page_free_etc(cache, page, &context.reservation);

				cache->ReleaseRefAndUnlock();
				return status;
			}

			// mark the page unbusy again
			cache->MarkPageUnbusy(page);

			DEBUG_PAGE_ACCESS_END(page);

			// Since we needed to unlock everything temporarily, the area
			// situation might have changed. So we need to restart the whole
			// process.
			cache->ReleaseRefAndUnlock();
			context.restart = true;
			return B_OK;
		}

		cache = context.cacheChainLocker.LockSourceCache();
	}

	if (page == NULL) {
		// There was no adequate page. Insert a clean one into the topmost cache.
		cache = context.topCache;

		// We don't need the other caches anymore.
		context.cacheChainLocker.Unlock(context.topCache);
		context.cacheChainLocker.SetTo(context.topCache);

		// allocate a clean page
		page = vm_page_allocate_page(&context.reservation,
			PAGE_STATE_ACTIVE | VM_PAGE_ALLOC_CLEAR);
		FTRACE(("vm_soft_fault: just allocated page 0x%" B_PRIxPHYSADDR "\n",
			page->physical_page_number));

		// insert the new page into our cache
		cache->InsertPage(page, context.cacheOffset);
		context.pageAllocated = true;
	} else if (page->Cache() != context.topCache && context.isWrite) {
		// We have a page that has the data we want, but in the wrong cache
		// object so we need to copy it and stick it into the top cache.
		vm_page* sourcePage = page;

		// TODO: If memory is low, it might be a good idea to steal the page
		// from our source cache -- if possible, that is.
		FTRACE(("get new page, copy it, and put it into the topmost cache\n"));
		page = vm_page_allocate_page(&context.reservation, PAGE_STATE_ACTIVE);

		// To not needlessly kill concurrency we unlock all caches but the top
		// one while copying the page. Lacking another mechanism to ensure that
		// the source page doesn't disappear, we mark it busy.
		sourcePage->busy = true;
		context.cacheChainLocker.UnlockKeepRefs(true);

		// copy the page
		vm_memcpy_physical_page(page->physical_page_number * B_PAGE_SIZE,
			sourcePage->physical_page_number * B_PAGE_SIZE);

		context.cacheChainLocker.RelockCaches(true);
		sourcePage->Cache()->MarkPageUnbusy(sourcePage);
		sourcePage->Cache()->IncrementCopiedPagesCount();

		// insert the new page into our cache
		context.topCache->InsertPage(page, context.cacheOffset);
		context.pageAllocated = true;
		context.copiedPage = sourcePage;
	} else
		DEBUG_PAGE_ACCESS_START(page);

	context.page = page;
	return B_OK;
}


/*!	Unmaps the page that was copied into the top cache from all other areas of
	that cache. They would continue to show the old page otherwise.
	The caches must be locked.

	\param area The area the page fault was in. It is left alone.
	\param waiter Used, if the page is wired in one of the areas.
	\return \c true on success, \c false, if the caller has to undo the copy,
		wait for \a waiter, and start over.
*/
static bool
fault_unmap_copied_page(PageFaultContext& context, VMArea* area,
	VMAreaUnwiredWaiter& waiter)
{
	for (VMArea* other = context.topCache->areas.First(); other != NULL;
			other = context.topCache->areas.GetNext(other)) {
		if (other == area || !is_page_in_area(other, context.page))
			continue;

		const addr_t address = virtual_page_address(other, context.page);
		VMTranslationMap* map = other->address_space->TranslationMap();

		map->Lock();
		phys_addr_t physicalAddress;
		uint32 flags;
		const bool isMapped
			= map->Query(address, &physicalAddress, &flags) == B_OK
				&& (flags & PAGE_PRESENT) != 0
				&& physicalAddress / B_PAGE_SIZE
					== context.copiedPage->physical_page_number;
		map->Unlock();
		if (!isMapped)
			continue;

		// The page cannot be wired for writing, since it isn't in the top
		// cache. See also vm_soft_fault().
		if (other->AddWaiterIfWired(&waiter, address, B_PAGE_SIZE,
				VMArea::IGNORE_WRITE_WIRED_RANGES)) {
			return false;
		}

		DEBUG_PAGE_ACCESS_START(context.copiedPage);
		unmap_page(other, address);
		DEBUG_PAGE_ACCESS_END(context.copiedPage);
	}

	return true;
}


/*!	Makes sure the address in the given address space is mapped.

	\param addressSpace The address space.
	\param originalAddress The address. Doesn't need to be page aligned.
	\param isWrite If \c true the address shall be write-accessible.
	\param isUser If \c true the access is requested by a userland team.
	\param wirePage On success, if non \c NULL, the wired count of the page
		mapped at the given address is incremented and the page is returned
		via this parameter.
	\return \c B_OK on success, another error code otherwise.
*/
status_t
vm_soft_fault(VMAddressSpace* addressSpace, addr_t originalAddress,
	bool isWrite, bool isExecute, bool isUser, vm_page** wirePage)
{
	FTRACE(("vm_soft_fault: thid 0x%" B_PRIx32 " address 0x%" B_PRIxADDR ", "
		"isWrite %d, isUser %d\n", thread_get_current_thread_id(),
		originalAddress, isWrite, isUser));

	PageFaultContext context(addressSpace, isWrite);

	addr_t address = ROUNDDOWN(originalAddress, B_PAGE_SIZE);
	status_t status = B_OK;

	addressSpace->IncrementFaultCount();

	// We may need up to 2 pages plus pages needed for mapping them -- reserving
	// the pages upfront makes sure we don't have any cache locked, so that the
	// page daemon/thief can do their job without problems.
	size_t reservePages = 2 + context.map->MaxPagesNeededToMap(originalAddress,
		originalAddress);
	context.addressSpaceLocker.Unlock();
	vm_page_reserve_pages(&context.reservation, reservePages,
		addressSpace == VMAddressSpace::Kernel()
			? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER);

#ifdef TRACE_FAULTS
	const bool logFaults = true;
#else
	const bool logFaults = !isUser;
#endif
	while (true) {
		context.addressSpaceLocker.Lock();

		// get the area the fault was in
		VMArea* area = addressSpace->LookupArea(address);
		if (area == NULL) {
			if (logFaults) {
				dprintf("vm_soft_fault: va 0x%lx not covered by area in address "
					"space\n", originalAddress);
			}
			TPF(PageFaultError(-1,
				VMPageFaultTracing::PAGE_FAULT_ERROR_NO_AREA));
			status = B_BAD_ADDRESS;
			break;
		}

		// check permissions
		uint32 protection = get_area_page_protection(area, address);
		if (isUser && (protection & B_USER_PROTECTION) == 0
				&& (area->protection & B_KERNEL_AREA) != 0) {
			if (logFaults) {
				dprintf("user access on kernel area 0x%" B_PRIx32 " at %p\n",
					area->id, (void*)originalAddress);
			}
			TPF(PageFaultError(area->id,
				VMPageFaultTracing::PAGE_FAULT_ERROR_KERNEL_ONLY));
			status = B_PERMISSION_DENIED;
			break;
		}
		if (isWrite && (protection
				& (B_WRITE_AREA | (isUser ? 0 : B_KERNEL_WRITE_AREA))) == 0) {
			if (logFaults) {
				dprintf("write access attempted on write-protected area 0x%"
					B_PRIx32 " at %p\n", area->id, (void*)originalAddress);
			}
			TPF(PageFaultError(area->id,
				VMPageFaultTracing::PAGE_FAULT_ERROR_WRITE_PROTECTED));
			status = B_PERMISSION_DENIED;
			break;
		} else if (isExecute && (protection
				& (B_EXECUTE_AREA | (isUser ? 0 : B_KERNEL_EXECUTE_AREA))) == 0) {
			if (logFaults) {
				dprintf("instruction fetch attempted on execute-protected area 0x%"
					B_PRIx32 " at %p\n", area->id, (void*)originalAddress);
			}
			TPF(PageFaultError(area->id,
				VMPageFaultTracing::PAGE_FAULT_ERROR_EXECUTE_PROTECTED));
			status = B_PERMISSION_DENIED;
			break;
		} else if (!isWrite && !isExecute && (protection
				& (B_READ_AREA | (isUser ? 0 : B_KERNEL_READ_AREA))) == 0) {
			if (logFaults) {
				dprintf("read access attempted on read-protected area 0x%" B_PRIx32
					" at %p\n", area->id, (void*)originalAddress);
			}
			TPF(PageFaultError(area->id,
				VMPageFaultTracing::PAGE_FAULT_ERROR_READ_PROTECTED));
			status = B_PERMISSION_DENIED;
			break;
		}

		// We have the area, it was a valid access, so let's try to resolve the
		// page fault now.
		// At first, the top most cache from the area is investigated.

		context.Prepare(vm_area_get_locked_cache(area),
			address - area->Base() + area->cache_offset);

		// See if this cache has a fault handler -- this will do all the work
		// for us.
		{
			// Note, since the page fault is resolved with interrupts enabled,
			// the fault handler could be called more than once for the same
			// reason -- the store must take this into account.
			status = context.topCache->Fault(addressSpace, context.cacheOffset);
			if (status != B_BAD_HANDLER)
				break;
		}

		// The top most cache has no fault handler, so let's see if the cache or
		// its sources already have the page we're searching for (we're going
		// from top to bottom).
		status = fault_get_page(context);
		if (status != B_OK) {
			TPF(PageFaultError(area->id, status));
			break;
		}

		if (context.restart)
			continue;

		if (context.copiedPage != NULL) {
			VMAreaUnwiredWaiter waiter;
			if (!fault_unmap_copied_page(context, area, waiter)) {
				// Remove the copy again, unlock everything, and wait.
				context.topCache->RemovePage(context.page);
				vm_page_free_etc(context.topCache, context.page,
					&context.reservation);

				context.UnlockAll();
				waiter.waitEntry.Wait();
				continue;
			}
		}

		// All went fine, all there is left to do is to map the page into the
		// address space.
		TPF(PageFaultDone(area->id, context.topCache, context.page->Cache(),
			context.page));

		// If the page doesn't reside in the area's cache, we need to make sure
		// it's mapped in read-only, so that we cannot overwrite someone else's
		// data (copy-on-write)
		uint32 newProtection = protection;
		if (context.page->Cache() != context.topCache && !isWrite)
			newProtection &= ~(B_WRITE_AREA | B_KERNEL_WRITE_AREA);

		bool unmapPage = false;
		bool mapPage = true;

		// check whether there's already a page mapped at the address
		context.map->Lock();

		phys_addr_t physicalAddress;
		uint32 flags;
		vm_page* mappedPage = NULL;
		if (context.map->Query(address, &physicalAddress, &flags) == B_OK
			&& (flags & PAGE_PRESENT) != 0
			&& (mappedPage = vm_lookup_page(physicalAddress / B_PAGE_SIZE))
				!= NULL) {
			// Yep there's already a page. If it's ours, we can simply adjust
			// its protection. Otherwise we have to unmap it.
			if (mappedPage == context.page) {
				// If the page already has the protections we want (because
				// another thread took care of it already), don't re-protect.
				// The area's protection can also hold flags that aren't page
				// protection, like B_SHARED_AREA; Query() never returns them.
				const uint32 pageProtection = newProtection
					& (B_KERNEL_PROTECTION | B_USER_PROTECTION);
				if ((flags & pageProtection) != pageProtection) {
					// Note: We assume that ProtectPage() is atomic (i.e. the
					// page isn't temporarily unmapped), otherwise we'd have
					// to make sure it isn't wired.
					context.map->ProtectPage(area, address, newProtection);
				}
				mapPage = false;
			} else
				unmapPage = true;
		}

		context.map->Unlock();

		if (unmapPage) {
			// If the page is wired, we can't unmap it. Wait until it is unwired
			// again and restart. Note that the page cannot be wired for
			// writing, since it it isn't in the topmost cache. So we can safely
			// ignore ranges wired for writing (our own and other concurrent
			// wiring attempts in progress) and in fact have to do that to avoid
			// a deadlock.
			VMAreaUnwiredWaiter waiter;
			if (area->AddWaiterIfWired(&waiter, address, B_PAGE_SIZE,
					VMArea::IGNORE_WRITE_WIRED_RANGES)) {
				// unlock everything and wait
				if (context.pageAllocated) {
					// ... but since we allocated a page and inserted it into
					// the top cache, remove and free it first. Otherwise we'd
					// have a page from a lower cache mapped while an upper
					// cache has a page that would shadow it.
					context.topCache->RemovePage(context.page);
					vm_page_free_etc(context.topCache, context.page,
						&context.reservation);
				} else
					DEBUG_PAGE_ACCESS_END(context.page);

				context.UnlockAll();
				waiter.waitEntry.Wait();
				continue;
			}

			// Note: The mapped page is a page of a lower cache. We are
			// guaranteed to have that cached locked, our new page is a copy of
			// that page, and the page is not busy. The logic for that guarantee
			// is as follows: Since the page is mapped, it must live in the top
			// cache (ruled out above) or any of its lower caches, and there is
			// (was before the new page was inserted) no other page in any
			// cache between the top cache and the page's cache (otherwise that
			// would be mapped instead). That in turn means that our algorithm
			// must have found it and therefore it cannot be busy either.
			DEBUG_PAGE_ACCESS_START(mappedPage);
			unmap_page(area, address);
			DEBUG_PAGE_ACCESS_END(mappedPage);
		}

		if (mapPage) {
			if (map_page(area, context.page, address, newProtection,
					&context.reservation) != B_OK) {
				// Mapping can only fail, when the page mapping object couldn't
				// be allocated. Save for the missing mapping everything is
				// fine, though. If this was a regular page fault, we'll simply
				// leave and probably fault again. To make sure we'll have more
				// luck then, we ensure that the minimum object reserve is
				// available.
				DEBUG_PAGE_ACCESS_END(context.page);

				context.UnlockAll();

				if (object_cache_reserve(page_mapping_object_cache_for(
							context.page->physical_page_number), 1, 0)
						!= B_OK) {
					// Apparently the situation is serious. (We ought to have
					// blocked waiting for pages or failed to reserve memory
					// before now.)
					panic("vm_soft_fault: failed to allocate mapping object for page %p",
						context.page);
					status = B_NO_MEMORY;
				} else if (wirePage != NULL) {
					// The caller expects us to wire the page. Since
					// object_cache_reserve() succeeded, we should now be able
					// to allocate a mapping structure. Restart.
					continue;
				}

				break;
			}
		} else if (context.page->State() == PAGE_STATE_INACTIVE)
			vm_page_set_state(context.page, PAGE_STATE_ACTIVE);

		// also wire the page, if requested
		if (wirePage != NULL && status == B_OK) {
			increment_page_wired_count(context.page);
			*wirePage = context.page;
		}

		context.page->Cache()->IncrementFaultCount();

		DEBUG_PAGE_ACCESS_END(context.page);
		break;
	}

	return status;
}


status_t
vm_get_physical_page(phys_addr_t paddr, addr_t* _vaddr, void** _handle)
{
	return sPhysicalPageMapper->GetPage(paddr, _vaddr, _handle);
}

status_t
vm_put_physical_page(addr_t vaddr, void* handle)
{
	return sPhysicalPageMapper->PutPage(vaddr, handle);
}


status_t
vm_get_physical_page_current_cpu(phys_addr_t paddr, addr_t* _vaddr,
	void** _handle)
{
	return sPhysicalPageMapper->GetPageCurrentCPU(paddr, _vaddr, _handle);
}

status_t
vm_put_physical_page_current_cpu(addr_t vaddr, void* handle)
{
	return sPhysicalPageMapper->PutPageCurrentCPU(vaddr, handle);
}


status_t
vm_get_physical_page_debug(phys_addr_t paddr, addr_t* _vaddr, void** _handle)
{
	return sPhysicalPageMapper->GetPageDebug(paddr, _vaddr, _handle);
}

status_t
vm_put_physical_page_debug(addr_t vaddr, void* handle)
{
	return sPhysicalPageMapper->PutPageDebug(vaddr, handle);
}


static off_t
vm_available_memory_locked()
{
#if ENABLE_SWAP_SUPPORT
	// If swap is in use, then either of these may be larger than the other,
	// so we have to take the minimum of both.
	return std::min(sAvailableMemory, sAvailableMemoryAndSwap);
#else
	return sAvailableMemory;
#endif
}


void
vm_get_info(system_info* info)
{
	swap_get_info(info);

	InterruptsWriteSpinLocker locker(sAvailableMemoryLock);
	info->needed_memory = sNeededMemory;
	info->free_memory = vm_available_memory_locked();
}


uint32
vm_num_page_faults(void)
{
	return sPageFaults;
}


/*!	How many page faults on user memory there were so far, and how long
	threads spent in them. The OOM killer tells thrashing by them.
*/
void
vm_get_user_fault_stats(int64* _faults, bigtime_t* _faultTime)
{
	*_faults = atomic_get64(&sUserFaults);
	*_faultTime = atomic_get64(&sUserFaultTime);
}


off_t
vm_available_memory(void)
{
	InterruptsWriteSpinLocker locker(sAvailableMemoryLock);
	return vm_available_memory_locked();
}


/*!	Whether vm_available_memory() is low for want of RAM rather than of
	memory and swap: memory that can be swapped out is reserved from the
	latter only, so a team that holds it gives back none of the former.
*/
bool
vm_available_memory_is_ram(void)
{
#if ENABLE_SWAP_SUPPORT
	InterruptsWriteSpinLocker locker(sAvailableMemoryLock);
	return sAvailableMemory < sAvailableMemoryAndSwap;
#else
	return false;
#endif
}


/*!	Like vm_available_memory(), but only for use in the kernel
	debugger.
*/
off_t
vm_available_memory_debug(void)
{
	return sAvailableMemory;
}


off_t
vm_available_not_needed_memory(void)
{
	InterruptsWriteSpinLocker locker(sAvailableMemoryLock);
	return vm_available_memory_locked() - sNeededMemory;
}


/*!	Like vm_available_not_needed_memory(), but only for use in the kernel
	debugger.
*/
off_t
vm_available_not_needed_memory_debug(void)
{
	return vm_available_memory_locked() - sNeededMemory;
}


size_t
vm_kernel_address_space_left(void)
{
	return VMAddressSpace::Kernel()->FreeSpace();
}


void
vm_unreserve_memory(uint64 amount)
{
	ASSERT((amount % B_PAGE_SIZE) == 0);

	if (amount == 0)
		return;

	InterruptsReadSpinLocker readLocker(sAvailableMemoryLock);
#if ENABLE_SWAP_SUPPORT
	atomic_add64(&sAvailableMemoryAndSwap, amount);
#endif
	atomic_add64(&sAvailableMemory, amount);
}


#if ENABLE_SWAP_SUPPORT
void
vm_unreserve_memory_or_swap(uint64 amount)
{
	ASSERT((amount % B_PAGE_SIZE) == 0);

	if (amount == 0)
		return;

	InterruptsReadSpinLocker readLocker(sAvailableMemoryLock);
	atomic_add64(&sAvailableMemoryAndSwap, amount);
}
#endif


/*!	Lets a request of \a team wait until the OOM killer's victim gives its
	memory back, but not past \a limit.
*/
static void
wait_for_oom_victim(team_id team, bigtime_t limit, bigtime_t& timeout)
{
	const bigtime_t reclaim = std::min(oom_killer_reclaim_deadline(team),
		limit);
	if (reclaim > timeout)
		timeout = reclaim;
}


static status_t
vm_try_reserve_internal(int64& pool, uint32 resource,
	int64 amount, int priority, bigtime_t absoluteTimeout)
{
	ASSERT((amount % B_PAGE_SIZE) == 0);
	ASSERT(priority >= 0 && priority < (int)B_COUNT_OF(kMemoryReserveForPriority));
	TRACE(("try to reserve %" B_PRIuSIZE " bytes, %" B_PRIdOFF " left\n", amount, pool));

	const size_t reserve = kMemoryReserveForPriority[priority];

	// The sums below must not overflow: they turn negative then, any pool
	// has more than that, and the request is granted. What cannot be added
	// to itself and the reserve is more than there will ever be.
	if (amount < 0 || amount > (INT64_MAX - (int64)reserve) / 2)
		return B_NO_MEMORY;

	const int64 amountPlusReserve = amount + reserve;

	// Try with a read-lock and atomics first, but only if there's more than double
	// the amount of memory we're trying to reserve available, to avoid races.
	InterruptsReadSpinLocker readLocker(sAvailableMemoryLock);
	if (atomic_get64(&pool) > (amountPlusReserve + amount)) {
		if (atomic_add64(&pool, -amount) >= amountPlusReserve)
			return B_OK;

		// There wasn't actually enough, we must've raced. Undo what we just did.
		atomic_add64(&pool, amount);
	}
	readLocker.Unlock();

	InterruptsWriteSpinLocker writeLocker(sAvailableMemoryLock);

	if (pool >= amountPlusReserve) {
		pool -= amount;
		return B_OK;
	}

	if (absoluteTimeout <= system_time())
		return B_NO_MEMORY;

	// A user request that may wait at all waits for the memory of a team the
	// OOM killer is killing, however long that takes.
	// At most ten seconds more, since a page fault waits with locks held.
	const bigtime_t reclaimLimit = system_time() + 10000000;
	// only user requests wait for a victim; a system request can come
	// before there is a current team
	const team_id team = priority == VM_PRIORITY_USER
		? team_get_current_team_id() : -1;
	if (priority == VM_PRIORITY_USER)
		wait_for_oom_victim(team, reclaimLimit, absoluteTimeout);

	// loop until we're out of retries or the timeout occurs
	int32 retries = 3;
	do {
		sNeededMemory += amount;

		// call the low resource manager
		uint64 requirement = sNeededMemory - (pool - reserve);
		writeLocker.Unlock();
		low_resource(resource, requirement,
			B_ABSOLUTE_TIMEOUT, absoluteTimeout);
		// The request that makes the killer pick a victim only sees the
		// deadline now.
		if (priority == VM_PRIORITY_USER)
			wait_for_oom_victim(team, reclaimLimit, absoluteTimeout);
		writeLocker.Lock();

		sNeededMemory -= amount;

		if (pool >= amountPlusReserve) {
			pool -= amount;
			return B_OK;
		}

		// Users wait their whole timeout: the OOM killer's victim takes
		// longer to die than a few passes of the low resource handlers.
		const bigtime_t now = system_time();
		if (priority == VM_PRIORITY_USER && now < absoluteTimeout) {
			writeLocker.Unlock();
			snooze_until(std::min(now + 100000, absoluteTimeout),
				B_SYSTEM_TIMEBASE);
			writeLocker.Lock();

			// what was freed while we slept, also during the last 100 ms
			if (pool >= amountPlusReserve) {
				pool -= amount;
				return B_OK;
			}
		}
	} while ((priority == VM_PRIORITY_USER || --retries > 0)
		&& absoluteTimeout > system_time());

	return B_NO_MEMORY;
}


status_t
vm_try_reserve_memory(uint64 amount, int priority, bigtime_t timeout)
{
	timeout += system_time();

#if ENABLE_SWAP_SUPPORT
	// We have to reserve first from the "memory-and-swap" pool, and
	// only if that succeeds can we try to reserve from the "memory" pool.
	status_t status = vm_try_reserve_internal(sAvailableMemoryAndSwap, B_KERNEL_RESOURCE_MEMORY,
		amount, priority, timeout);
	if (status != B_OK)
		return status;

	status = vm_try_reserve_internal(sAvailableMemory, B_KERNEL_RESOURCE_MEMORY,
		amount, priority, timeout);
	if (status != B_OK)
		vm_unreserve_memory_or_swap(amount);
	return status;
#else
	return vm_try_reserve_internal(sAvailableMemory, B_KERNEL_RESOURCE_MEMORY,
		amount, priority, timeout);
#endif
}


#if ENABLE_SWAP_SUPPORT
status_t
vm_try_reserve_memory_or_swap(uint64 amount, int priority, bigtime_t timeout)
{
	timeout += system_time();

	// TODO: There should be a MEMORY_AND_SWAP resource; but since little (if any)
	// kernel memory can be swapped out, there's no point until userland can be
	// hooked into the low_resource system, too.
	return vm_try_reserve_internal(sAvailableMemoryAndSwap, B_KERNEL_RESOURCE_MEMORY,
		amount, priority, timeout);
}
#endif


status_t
vm_set_area_memory_type(area_id id, phys_addr_t physicalBase, uint32 type)
{
	// NOTE: The caller is responsible for synchronizing calls to this function!

	AddressSpaceReadLocker locker;
	VMArea* area;
	status_t status = locker.SetFromArea(id, area);
	if (status != B_OK)
		return status;

	// nothing to do, if the type doesn't change
	uint32 oldType = area->MemoryType();
	if (type == oldType)
		return B_OK;

	// set the memory type of the area and the mapped pages
	VMTranslationMap* map = area->address_space->TranslationMap();
	map->Lock();
	area->SetMemoryType(type);
	map->ProtectArea(area, area->protection);
	map->Unlock();

	// set the physical memory type
	status_t error = arch_vm_set_memory_type(area, physicalBase, type, NULL);
	if (error != B_OK) {
		// reset the memory type of the area and the mapped pages
		map->Lock();
		area->SetMemoryType(oldType);
		map->ProtectArea(area, area->protection);
		map->Unlock();
		return error;
	}

	return B_OK;

}


/*!	This function enforces some protection properties:
	 - kernel areas must be W^X (after kernel startup)
	 - if B_WRITE_AREA is set, B_KERNEL_WRITE_AREA is set as well
	 - if B_READ_AREA has been set, B_KERNEL_READ_AREA is also set
*/
static void
fix_protection(uint32* protection)
{
	if ((*protection & B_KERNEL_EXECUTE_AREA) != 0
		&& ((*protection & B_KERNEL_WRITE_AREA) != 0
			|| (*protection & B_WRITE_AREA) != 0)
		&& !gKernelStartup)
		panic("kernel areas cannot be both writable and executable!");

	if ((*protection & B_KERNEL_PROTECTION) == 0) {
		if ((*protection & B_WRITE_AREA) != 0)
			*protection |= B_KERNEL_WRITE_AREA;
		if ((*protection & B_READ_AREA) != 0)
			*protection |= B_KERNEL_READ_AREA;
	}
}


static status_t
check_protection(team_id& team, uint32* protection)
{
	if (team == B_CURRENT_TEAM)
		team = VMAddressSpace::CurrentID();
	if (team < 0)
		return B_BAD_TEAM_ID;

	fix_protection(protection);

	if (!arch_vm_supports_protection(team, *protection))
		return B_NOT_SUPPORTED;

	return B_OK;
}


static void
fill_area_info(struct VMArea* area, area_info* info, size_t size)
{
	// clear the bytes after the name and the padding, the info may be
	// copied to userland
	memset(info, 0, sizeof(area_info));
	strlcpy(info->name, area->name, B_OS_NAME_LENGTH);
	info->area = area->id;
	info->address = (void*)area->Base();
	info->size = area->Size();
	info->protection = area->protection;
	info->lock = area->wiring;
	info->team = area->address_space->ID();

	VMCache* cache = vm_area_get_locked_cache(area);

	// Note, this is a simplification; the cache could be larger than this area
	info->ram_size = cache->page_count * B_PAGE_SIZE;

	info->copy_count = cache->CopiedPagesCount();

	info->in_count = 0;
	info->out_count = 0;
		// TODO: retrieve real values here!

	vm_area_put_locked_cache(cache);
}


static status_t
vm_resize_area(area_id areaID, size_t newSize, bool kernel)
{
	// is newSize a multiple of B_PAGE_SIZE?
	if ((newSize & (B_PAGE_SIZE - 1)) != 0)
		return B_BAD_VALUE;

	// lock all affected address spaces and the cache
	VMArea* area;
	VMCache* cache;

	MultiAddressSpaceLocker locker;
	AreaCacheLocker cacheLocker;

	status_t status;
	size_t oldSize;
	bool anyKernelArea;
	bool restart;

	do {
		anyKernelArea = false;
		restart = false;

		locker.Unset();
		status = locker.AddAreaCacheAndLock(areaID, true, true, area, &cache);
		if (status != B_OK)
			return status;
		cacheLocker.SetTo(cache, true);	// already locked

		// enforce restrictions
		const team_id team = team_get_current_team_id();
		if (!kernel && (area->address_space == VMAddressSpace::Kernel()
				|| (area->protection & B_KERNEL_AREA) != 0)) {
			dprintf("vm_resize_area: team %" B_PRId32 " tried to "
				"resize kernel area %" B_PRId32 " (%s)\n",
				team, areaID, area->name);
			return B_NOT_ALLOWED;
		}
		if (!kernel && area->address_space->ID() != team) {
			// unless you're the kernel, you're only allowed to resize your own areas
			return B_NOT_ALLOWED;
		}

		oldSize = area->Size();
		if (newSize == oldSize)
			return B_OK;

		if (cache->type != CACHE_TYPE_RAM)
			return B_NOT_ALLOWED;

		if (oldSize < newSize) {
			// We need to check if all areas of this cache can be resized.
			for (VMArea* current = cache->areas.First(); current != NULL;
					current = cache->areas.GetNext(current)) {
				if (!current->address_space->CanResizeArea(current, newSize))
					return B_ERROR;
				anyKernelArea
					|= current->address_space == VMAddressSpace::Kernel();
			}
		} else {
			// Shrinking unmaps the end of every area of this cache. Only the
			// kernel may do that to an area of another team: that team may
			// be using the memory, and would fault on the pages that go.
			if (!kernel) {
				for (VMArea* current = cache->areas.First(); current != NULL;
						current = cache->areas.GetNext(current)) {
					if (current->address_space->ID() != team)
						return B_NOT_ALLOWED;
				}
			}

			// We must also make sure the affected ranges are not wired.
			for (VMArea* current = cache->areas.First(); current != NULL;
					current = cache->areas.GetNext(current)) {
				anyKernelArea
					|= current->address_space == VMAddressSpace::Kernel();

				if (wait_if_area_range_is_wired(current,
						current->Base() + newSize, oldSize - newSize, &locker,
						&cacheLocker)) {
					restart = true;
					break;
				}
			}
		}
	} while (restart);

	// Okay, looks good so far, so let's do it

	int priority = kernel && anyKernelArea
		? VM_PRIORITY_SYSTEM : VM_PRIORITY_USER;
	uint32 allocationFlags = kernel && anyKernelArea
		? HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE : 0;

	if (oldSize < newSize) {
		// Growing the cache can fail, so we do it first.
		status = cache->Resize(cache->virtual_base + newSize, priority);
		if (status != B_OK)
			return status;
	}

	for (VMArea* current = cache->areas.First(); current != NULL;
			current = cache->areas.GetNext(current)) {
		status = current->address_space->ResizeArea(current, newSize,
			allocationFlags);
		if (status != B_OK)
			break;

		// We also need to unmap all pages beyond the new size, if the area has
		// shrunk
		if (newSize < oldSize) {
			VMCacheChainLocker cacheChainLocker(cache);
			cacheChainLocker.LockAllSourceCaches();

			unmap_pages(current, current->Base() + newSize,
				oldSize - newSize);
			free_unused_paging_structures(current, current->Base() + newSize,
				oldSize - newSize);

			cacheChainLocker.Unlock(cache);
		}
	}

	if (status == B_OK) {
		// Shrink or grow individual page protections if in use.
		if (area->page_protections != NULL) {
			if (oldSize < newSize) {
				// init the additional page protections to that of the area
				const uint32 areaProtection = area->protection
					& (B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA);
				status = area->page_protections->PrepareSet(
					area->Base() + oldSize, newSize - oldSize, areaProtection,
					area_page_protections_allocation_flags(area));
				if (status == B_OK) {
					area->page_protections->Set(area->Base() + oldSize,
						newSize - oldSize, areaProtection);
				}
			} else {
				area->page_protections->Trim(area->Base(), newSize,
					area_page_protections_allocation_flags(area));
			}
		}
	}

	// shrinking the cache can't fail, so we do it now
	if (status == B_OK && newSize < oldSize)
		status = cache->Resize(cache->virtual_base + newSize, priority);

	if (status != B_OK) {
		// Something failed -- resize the areas back to their original size.
		// This can fail, too, in which case we're seriously screwed.
		for (VMArea* current = cache->areas.First(); current != NULL;
				current = cache->areas.GetNext(current)) {
			if (current->address_space->ResizeArea(current, oldSize,
					allocationFlags) != B_OK) {
				panic("vm_resize_area(): Failed and not being able to restore "
					"original state.");
			}
		}

		cache->Resize(cache->virtual_base + oldSize, priority);
	}

	// TODO: we must honour the lock restrictions of this area
	return status;
}


status_t
vm_memset_physical(phys_addr_t address, int value, phys_size_t length)
{
	return sPhysicalPageMapper->MemsetPhysical(address, value, length);
}


status_t
vm_memcpy_from_physical(void* to, phys_addr_t from, size_t length, bool user)
{
	return sPhysicalPageMapper->MemcpyFromPhysical(to, from, length, user);
}


status_t
vm_memcpy_to_physical(phys_addr_t to, const void* _from, size_t length,
	bool user)
{
	return sPhysicalPageMapper->MemcpyToPhysical(to, _from, length, user);
}


void
vm_memcpy_physical_page(phys_addr_t to, phys_addr_t from)
{
	return sPhysicalPageMapper->MemcpyPhysicalPage(to, from);
}


/** Validate that a memory range is either fully in kernel space, or fully in
 *  userspace */
static inline bool
validate_memory_range(const void* addr, size_t size)
{
	if (size == 0)
		return true;

	addr_t address = (addr_t)addr;
	addr_t addressEnd = address + size - 1;

	// Check for overflows on all addresses.
	if (addressEnd < address)
		return false;

	// Validate that the address range does not cross the kernel/user boundary.
	return IS_USER_ADDRESS(address) == IS_USER_ADDRESS(addressEnd);
}


//	#pragma mark - kernel public API


status_t
user_memcpy(void* to, const void* from, size_t size)
{
	if (!validate_memory_range(to, size) || !validate_memory_range(from, size))
		return B_BAD_ADDRESS;

	if (arch_cpu_user_memcpy(to, from, size) < B_OK)
		return B_BAD_ADDRESS;

	return B_OK;
}


/*!	\brief Copies at most (\a size - 1) characters from the string in \a from to
	the string in \a to, NULL-terminating the result.

	\param to Pointer to the destination C-string.
	\param from Pointer to the source C-string.
	\param size Size in bytes of the string buffer pointed to by \a to.

	\return strlen(\a from).
*/
ssize_t
user_strlcpy(char* to, const char* from, size_t size)
{
	if (to == NULL && size != 0)
		return B_BAD_VALUE;
	if (from == NULL)
		return B_BAD_ADDRESS;

	// Protect the source address from overflows.
	size_t maxSize = size;
	if ((addr_t)from + maxSize < (addr_t)from)
		maxSize -= (addr_t)from + maxSize;
	if (IS_USER_ADDRESS(from) && !IS_USER_ADDRESS((addr_t)from + maxSize))
		maxSize = USER_TOP - (addr_t)from;

	if (!validate_memory_range(to, maxSize))
		return B_BAD_ADDRESS;

	ssize_t result = arch_cpu_user_strlcpy(to, from, maxSize);
	if (result < 0)
		return result;

	// If we hit the address overflow boundary, fail.
	if ((size_t)result >= maxSize && maxSize < size)
		return B_BAD_ADDRESS;

	return result;
}


status_t
user_memset(void* s, char c, size_t count)
{
	if (!validate_memory_range(s, count))
		return B_BAD_ADDRESS;

	if (arch_cpu_user_memset(s, c, count) < B_OK)
		return B_BAD_ADDRESS;

	return B_OK;
}


/*!	Wires a single page at the given address.

	\param team The team whose address space the address belongs to. Supports
		also \c B_CURRENT_TEAM. If the given address is a kernel address, the
		parameter is ignored.
	\param address address The virtual address to wire down. Does not need to
		be page aligned.
	\param writable If \c true the page shall be writable.
	\param info On success the info is filled in, among other things
		containing the physical address the given virtual one translates to.
	\return \c B_OK, when the page could be wired, another error code otherwise.
*/
status_t
vm_wire_page(team_id team, addr_t address, bool writable,
	VMPageWiringInfo* info)
{
	addr_t pageAddress = ROUNDDOWN((addr_t)address, B_PAGE_SIZE);
	info->range.SetTo(pageAddress, B_PAGE_SIZE, writable, false);

	// compute the page protection that is required
	bool isUser = IS_USER_ADDRESS(address);
	uint32 requiredProtection = PAGE_PRESENT
		| B_KERNEL_READ_AREA | (isUser ? B_READ_AREA : 0);
	if (writable)
		requiredProtection |= B_KERNEL_WRITE_AREA | (isUser ? B_WRITE_AREA : 0);

	// get and read lock the address space
	VMAddressSpace* addressSpace = NULL;
	if (isUser) {
		if (team == B_CURRENT_TEAM)
			addressSpace = VMAddressSpace::GetCurrent();
		else
			addressSpace = VMAddressSpace::Get(team);
	} else
		addressSpace = VMAddressSpace::GetKernel();
	if (addressSpace == NULL)
		return B_ERROR;
	info->addressSpace = addressSpace;

	AddressSpaceReadLocker addressSpaceLocker(addressSpace, true);

	VMTranslationMap* map = addressSpace->TranslationMap();
	status_t error = B_OK;

	// get the area
	VMArea* area = addressSpace->LookupArea(pageAddress);
	if (area == NULL) {
		addressSpace->Put();
		return B_BAD_ADDRESS;
	}

	// Lock the area's top cache. This is a requirement for VMArea::Wire().
	VMCacheChainLocker cacheChainLocker(vm_area_get_locked_cache(area));

	// mark the area range wired
	area->Wire(&info->range);

	// Lock the area's cache chain and the translation map. Needed to look
	// up the page and play with its wired count.
	cacheChainLocker.LockAllSourceCaches();
	map->Lock();

	phys_addr_t physicalAddress;
	uint32 flags;
	vm_page* page;
	if (map->Query(pageAddress, &physicalAddress, &flags) == B_OK
		&& (flags & requiredProtection) == requiredProtection
		&& (page = vm_lookup_page(physicalAddress / B_PAGE_SIZE))
			!= NULL) {
		// Already mapped with the correct permissions -- just increment
		// the page's wired count.
		increment_page_wired_count(page);

		map->Unlock();
		cacheChainLocker.Unlock();
		addressSpaceLocker.Unlock();
	} else {
		// Let vm_soft_fault() map the page for us, if possible. We need
		// to fully unlock to avoid deadlocks. Since we have already
		// wired the area itself, nothing disturbing will happen with it
		// in the meantime.
		map->Unlock();
		cacheChainLocker.Unlock();
		addressSpaceLocker.Unlock();

		error = vm_soft_fault(addressSpace, pageAddress, writable, false,
			isUser, &page);

		if (error != B_OK) {
			// The page could not be mapped -- clean up.
			addressSpaceLocker.Lock();
			area = info->range.area;
				// cut_area() may have moved the range to a new area
			VMCache* cache = vm_area_get_locked_cache(area);
			area->Unwire(&info->range);
			cache->ReleaseRefAndUnlock();
			addressSpaceLocker.Unlock();
			addressSpace->Put();
			return error;
		}
	}

	info->physicalAddress
		= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE
			+ address % B_PAGE_SIZE;
	info->page = page;

	return B_OK;
}


/*!	Unwires a single page previously wired via vm_wire_page().

	\param info The same object passed to vm_wire_page() before.
*/
void
vm_unwire_page(VMPageWiringInfo* info)
{
	// lock the address space
	AddressSpaceReadLocker addressSpaceLocker(info->addressSpace, false);
		// takes over our reference
	VMArea* area = info->range.area;
		// read under the lock: cut_area() may move the range to a new area

	// lock the top cache
	VMCache* cache = vm_area_get_locked_cache(area);
	VMCacheChainLocker cacheChainLocker(cache);

	if (info->page->Cache() != cache) {
		// The page is not in the top cache, so we lock the whole cache chain
		// before touching the page's wired count.
		cacheChainLocker.LockAllSourceCaches();
	}

	decrement_page_wired_count(info->page);

	// remove the wired range from the range
	area->Unwire(&info->range);

	cacheChainLocker.Unlock();
}


/*!	Returns whether the given range is in the direct mapping of the physical
	memory, for architectures that have it outside of the kernel address space.
	There is no area for it, but it is always mapped and never paged out, so it
	needs no locking.
	vm_get_physical_page() returns such addresses, and buffers of I/O requests
	can end up in lock_memory_etc() and get_memory_map_etc() with them.
*/
static inline bool
is_physical_map_range(addr_t address, size_t size)
{
#if defined(KERNEL_PMAP_BASE) && KERNEL_PMAP_BASE > KERNEL_TOP
	return address >= KERNEL_PMAP_BASE && size <= KERNEL_PMAP_SIZE
		&& address - KERNEL_PMAP_BASE <= KERNEL_PMAP_SIZE - size;
#else
	return false;
#endif
}


/*!	Wires down the given address range in the specified team's address space.

	If successful the function
	- acquires a reference to the specified team's address space,
	- adds respective wired ranges to all areas that intersect with the given
	  address range,
	- makes sure all pages in the given address range are mapped with the
	  requested access permissions and increments their wired count.

	It fails, when \a team doesn't specify a valid address space, when any part
	of the specified address range is not covered by areas, when the concerned
	areas don't allow mapping with the requested permissions, or when mapping
	failed for another reason.

	When successful the call must be balanced by a unlock_memory_etc() call with
	the exact same parameters.

	\param team Identifies the address (via team ID). \c B_CURRENT_TEAM is
		supported.
	\param address The start of the address range to be wired.
	\param numBytes The size of the address range to be wired.
	\param flags Flags. Currently only \c B_READ_DEVICE is defined, which
		requests that the range must be wired writable ("read from device
		into memory").
	\return \c B_OK on success, another error code otherwise.
*/
status_t
lock_memory_etc(team_id team, void* address, size_t numBytes, uint32 flags)
{
	if (is_physical_map_range((addr_t)address, numBytes))
		return B_OK;

	addr_t lockBaseAddress = ROUNDDOWN((addr_t)address, B_PAGE_SIZE);
	addr_t lockEndAddress = ROUNDUP((addr_t)address + numBytes, B_PAGE_SIZE);

	// compute the page protection that is required
	bool isUser = IS_USER_ADDRESS(address);
	bool writable = (flags & B_READ_DEVICE) != 0;
	uint32 requiredProtection = PAGE_PRESENT
		| B_KERNEL_READ_AREA | (isUser ? B_READ_AREA : 0);
	if (writable)
		requiredProtection |= B_KERNEL_WRITE_AREA | (isUser ? B_WRITE_AREA : 0);

	uint32 mallocFlags = isUser
		? 0 : HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE;

	// get and read lock the address space
	VMAddressSpace* addressSpace = NULL;
	if (isUser) {
		if (team == B_CURRENT_TEAM)
			addressSpace = VMAddressSpace::GetCurrent();
		else
			addressSpace = VMAddressSpace::Get(team);
	} else
		addressSpace = VMAddressSpace::GetKernel();
	if (addressSpace == NULL)
		return B_ERROR;

	AddressSpaceReadLocker addressSpaceLocker(addressSpace, true);
		// We get a new address space reference here. The one we got above will
		// be freed by unlock_memory_etc().

	VMTranslationMap* map = addressSpace->TranslationMap();
	status_t error = B_OK;

	// iterate through all concerned areas
	addr_t nextAddress = lockBaseAddress;
	while (nextAddress != lockEndAddress) {
		// get the next area
		VMArea* area = addressSpace->LookupArea(nextAddress);
		if (area == NULL) {
			error = B_BAD_ADDRESS;
			break;
		}

		addr_t areaStart = nextAddress;
		addr_t areaEnd = std::min(lockEndAddress, area->Base() + area->Size());

		// allocate the wired range (do that before locking the cache to avoid
		// deadlocks)
		VMAreaWiredRange* range = new(malloc_flags(mallocFlags))
			VMAreaWiredRange(areaStart, areaEnd - areaStart, writable, true);
		if (range == NULL) {
			error = B_NO_MEMORY;
			break;
		}

		// Lock the area's top cache. This is a requirement for VMArea::Wire().
		VMCacheChainLocker cacheChainLocker(vm_area_get_locked_cache(area));

		// mark the area range wired
		area->Wire(range);

		// Depending on the area cache type and the wiring, we may not need to
		// look at the individual pages.
		if (area->cache_type == CACHE_TYPE_NULL
			|| area->cache_type == CACHE_TYPE_DEVICE
			|| area->wiring == B_FULL_LOCK
			|| area->wiring == B_CONTIGUOUS) {
			nextAddress = areaEnd;
			continue;
		}

		// We may unlock everything below to fault pages in. Until all pages
		// are wired, an unlock_memory_etc() of the same range from another
		// thread must not take this range for its own and free it.
		range->wiringInProgress = true;

		// Lock the area's cache chain and the translation map. Needed to look
		// up pages and play with their wired count.
		cacheChainLocker.LockAllSourceCaches();
		map->Lock();

		// iterate through the pages and wire them
		for (; nextAddress != areaEnd; nextAddress += B_PAGE_SIZE) {
			phys_addr_t physicalAddress;
			uint32 pageFlags;

			vm_page* page;
			if (map->Query(nextAddress, &physicalAddress, &pageFlags) == B_OK
				&& (pageFlags & requiredProtection) == requiredProtection
				&& (page = vm_lookup_page(physicalAddress / B_PAGE_SIZE))
					!= NULL) {
				// Already mapped with the correct permissions -- just increment
				// the page's wired count.
				increment_page_wired_count(page);
			} else {
				// Let vm_soft_fault() map the page for us, if possible. We need
				// to fully unlock to avoid deadlocks. Since we have already
				// wired the area itself, nothing disturbing will happen with it
				// in the meantime.
				map->Unlock();
				cacheChainLocker.Unlock();
				addressSpaceLocker.Unlock();

				error = vm_soft_fault(addressSpace, nextAddress, writable,
					false, isUser, &page);

				addressSpaceLocker.Lock();
				area = range->area;
					// cut_area() may have moved the range to a new area
				cacheChainLocker.SetTo(vm_area_get_locked_cache(area));
				cacheChainLocker.LockAllSourceCaches();
				map->Lock();
			}

			if (error != B_OK)
				break;

			if (writable) {
				// The device writes to the page behind the page tables' back,
				// so their modified flag won't tell. Without this, a clean
				// page whose data is also in swap could be dropped after the
				// I/O, and the old data read back from swap.
				page->modified = true;
			}
		}

		map->Unlock();

		if (error == B_OK) {
			range->wiringInProgress = false;
			cacheChainLocker.Unlock();
		} else {
			// An error occurred, so abort right here. If the current address
			// is the first in this area, unwire the area, since we won't get
			// to it when reverting what we've done so far.
			if (nextAddress == areaStart) {
				area->Unwire(range);
				cacheChainLocker.Unlock();
				range->~VMAreaWiredRange();
				free_etc(range, mallocFlags);
			} else {
				// remove the part we couldn't wire before bailing out with unlock_memory_etc()
				range->size -= areaEnd - nextAddress;
				range->wiringInProgress = false;
				cacheChainLocker.Unlock();
			}

			break;
		}
	}

	if (error != B_OK) {
		// An error occurred, so unwire all that we've already wired. Note that
		// even if not a single page was wired, unlock_memory_etc() is called
		// to put the address space reference.
		addressSpaceLocker.Unlock();
		unlock_memory_etc(team, (void*)lockBaseAddress,
			nextAddress - lockBaseAddress, flags);
	}

	return error;
}


status_t
lock_memory(void* address, size_t numBytes, uint32 flags)
{
	return lock_memory_etc(B_CURRENT_TEAM, address, numBytes, flags);
}


/*!	Unwires an address range previously wired with lock_memory_etc().

	Note that a call to this function must balance a previous lock_memory_etc()
	call with exactly the same parameters.
*/
status_t
unlock_memory_etc(team_id team, void* address, size_t numBytes, uint32 flags)
{
	if (is_physical_map_range((addr_t)address, numBytes))
		return B_OK;

	addr_t lockBaseAddress = ROUNDDOWN((addr_t)address, B_PAGE_SIZE);
	addr_t lockEndAddress = ROUNDUP((addr_t)address + numBytes, B_PAGE_SIZE);

	// compute the page protection that is required
	bool isUser = IS_USER_ADDRESS(address);
	bool writable = (flags & B_READ_DEVICE) != 0;
	uint32 requiredProtection = PAGE_PRESENT
		| B_KERNEL_READ_AREA | (isUser ? B_READ_AREA : 0);
	if (writable)
		requiredProtection |= B_KERNEL_WRITE_AREA | (isUser ? B_WRITE_AREA : 0);

	uint32 mallocFlags = isUser
		? 0 : HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE;

	// get and read lock the address space
	VMAddressSpace* addressSpace = NULL;
	if (isUser) {
		if (team == B_CURRENT_TEAM)
			addressSpace = VMAddressSpace::GetCurrent();
		else
			addressSpace = VMAddressSpace::Get(team);
	} else
		addressSpace = VMAddressSpace::GetKernel();
	if (addressSpace == NULL)
		return B_ERROR;

	AddressSpaceReadLocker addressSpaceLocker(addressSpace, false);
		// Take over the address space reference. We don't unlock until we're
		// done.

	VMTranslationMap* map = addressSpace->TranslationMap();
	status_t error = B_OK;

	// iterate through all concerned areas
	addr_t nextAddress = lockBaseAddress;
	while (nextAddress != lockEndAddress) {
		// get the next area
		VMArea* area = addressSpace->LookupArea(nextAddress);
		if (area == NULL) {
			error = B_BAD_ADDRESS;
			break;
		}

		addr_t areaStart = nextAddress;
		addr_t areaEnd = std::min(lockEndAddress, area->Base() + area->Size());

		// Lock the area's top cache. This is a requirement for
		// VMArea::Unwire().
		VMCacheChainLocker cacheChainLocker(vm_area_get_locked_cache(area));

		// Depending on the area cache type and the wiring, we may not need to
		// look at the individual pages.
		if (area->cache_type == CACHE_TYPE_NULL
			|| area->cache_type == CACHE_TYPE_DEVICE
			|| area->wiring == B_FULL_LOCK
			|| area->wiring == B_CONTIGUOUS) {
			// unwire the range (to avoid deadlocks we delete the range after
			// unlocking the cache)
			nextAddress = areaEnd;
			VMAreaWiredRange* range = area->Unwire(areaStart,
				areaEnd - areaStart, writable);
			cacheChainLocker.Unlock();
			if (range != NULL) {
				range->~VMAreaWiredRange();
				free_etc(range, mallocFlags);
			}
			continue;
		}

		// Lock the area's cache chain and the translation map. Needed to look
		// up pages and play with their wired count.
		cacheChainLocker.LockAllSourceCaches();
		map->Lock();

		// iterate through the pages and unwire them
		for (; nextAddress != areaEnd; nextAddress += B_PAGE_SIZE) {
			phys_addr_t physicalAddress;
			uint32 pageFlags;

			vm_page* page;
			if (map->Query(nextAddress, &physicalAddress, &pageFlags) == B_OK
				&& (pageFlags & PAGE_PRESENT) != 0
				&& (page = vm_lookup_page(physicalAddress / B_PAGE_SIZE)) != NULL) {
				// Already mapped with the correct permissions -- just increment
				// the page's wired count.
				decrement_page_wired_count(page);
			} else {
				panic("unlock_memory_etc(): Failed to unwire page: address "
					"space %p, address: %#" B_PRIxADDR, addressSpace,
					nextAddress);
				error = B_BAD_VALUE;
				break;
			}

			if (writable && (flags & B_DMA_IO) != 0) {
				// DMA writes to physical memory likely won't have marked
				// pages as modified, so we need to do that here.
				page->modified = true;
			}
		}

		map->Unlock();

		// All pages are unwired. Remove the area's wired range as well (to
		// avoid deadlocks we delete the range after unlocking the cache).
		VMAreaWiredRange* range = area->Unwire(areaStart,
			areaEnd - areaStart, writable);

		cacheChainLocker.Unlock();

		if (range != NULL) {
			range->~VMAreaWiredRange();
			free_etc(range, mallocFlags);
		}

		if (error != B_OK)
			break;
	}

	// get rid of the address space reference lock_memory_etc() acquired
	addressSpace->Put();

	return error;
}


status_t
unlock_memory(void* address, size_t numBytes, uint32 flags)
{
	return unlock_memory_etc(B_CURRENT_TEAM, address, numBytes, flags);
}


/*!	Similar to get_memory_map(), but also allows to specify the address space
	for the memory in question and has a saner semantics.
	Returns \c B_OK when the complete range could be translated or
	\c B_BUFFER_OVERFLOW, if the provided array wasn't big enough. In either
	case the actual number of entries is written to \c *_numEntries. Any other
	error case indicates complete failure; \c *_numEntries will be set to \c 0
	in this case.
*/
status_t
get_memory_map_etc(team_id team, const void* address, size_t numBytes,
	physical_entry* table, uint32* _numEntries)
{
	uint32 numEntries = *_numEntries;
	*_numEntries = 0;

	TRACE(("get_memory_map_etc(%" B_PRId32 ", %p, %lu bytes, %" B_PRIu32 " "
		"entries)\n", team, address, numBytes, numEntries));

	if (numEntries == 0 || numBytes == 0)
		return B_BAD_VALUE;

	addr_t virtualAddress = (addr_t)address;
	addr_t pageOffset = virtualAddress % B_PAGE_SIZE;

#ifdef KERNEL_PMAP_BASE
	if (is_physical_map_range(virtualAddress, numBytes)) {
		table[0].address = virtualAddress - KERNEL_PMAP_BASE;
		table[0].size = numBytes;
		*_numEntries = 1;
		return B_OK;
	}
#endif

	// get the address space
	VMAddressSpace* addressSpace;
	if (IS_USER_ADDRESS(virtualAddress)) {
		if (team == B_CURRENT_TEAM)
			addressSpace = VMAddressSpace::GetCurrent();
		else
			addressSpace = VMAddressSpace::Get(team);
	} else
		addressSpace = VMAddressSpace::GetKernel();
	if (addressSpace == NULL)
		return B_ERROR;

	VMAddressSpacePutter addressSpacePutter(addressSpace);

	VMTranslationMap* map = addressSpace->TranslationMap();
	const bool interrupts = are_interrupts_enabled();
	if (interrupts)
		map->Lock();

	status_t status = B_OK;
	int32 index = -1;
	while (numBytes > 0) {
		phys_addr_t physicalAddress;
		uint32 flags;
		if (interrupts) {
			status = map->Query(virtualAddress - pageOffset,
				&physicalAddress, &flags);
		} else {
			status = map->QueryInterrupt(virtualAddress - pageOffset,
				&physicalAddress, &flags);
		}
		if (status < B_OK)
			break;
		if ((flags & PAGE_PRESENT) == 0) {
			panic("get_memory_map() called on unmapped memory!");
			return B_BAD_ADDRESS;
		}

		addr_t bytes = min_c(numBytes, B_PAGE_SIZE - pageOffset);
		if (pageOffset > 0) {
			physicalAddress += pageOffset;
			pageOffset = 0;
		}

		// need to switch to the next physical_entry?
		if (index < 0 || table[index].address
				!= physicalAddress - table[index].size) {
			if ((uint32)++index + 1 > numEntries) {
				// table too small
				break;
			}
			table[index].address = physicalAddress;
			table[index].size = bytes;
		} else {
			// page does fit in current entry
			table[index].size += bytes;
		}

		virtualAddress += bytes;
		numBytes -= bytes;
	}

	if (interrupts)
		map->Unlock();

	if (status != B_OK)
		return status;

	if ((uint32)index + 1 > numEntries) {
		*_numEntries = index;
		return B_BUFFER_OVERFLOW;
	}

	*_numEntries = index + 1;
	return B_OK;
}


/*!	According to the BeBook, this function should always succeed.
	This is no longer the case.
*/
extern "C" int32
__get_memory_map_haiku(const void* address, size_t numBytes,
	physical_entry* table, int32 numEntries)
{
	uint32 entriesRead = numEntries;
	status_t error = get_memory_map_etc(B_CURRENT_TEAM, address, numBytes,
		table, &entriesRead);
	if (error != B_OK)
		return error;

	// close the entry list

	// if it's only one entry, we will silently accept the missing ending
	if (numEntries == 1)
		return B_OK;

	if (entriesRead + 1 > (uint32)numEntries)
		return B_BUFFER_OVERFLOW;

	table[entriesRead].address = 0;
	table[entriesRead].size = 0;

	return B_OK;
}


area_id
area_for(void* address)
{
	return vm_area_for((addr_t)address, true);
}


area_id
find_area(const char* name)
{
	return VMAreas::Find(name);
}


status_t
_get_area_info(area_id id, area_info* info, size_t size)
{
	if (size != sizeof(area_info) || info == NULL)
		return B_BAD_VALUE;

	AddressSpaceReadLocker locker;
	VMArea* area;
	status_t status = locker.SetFromArea(id, area);
	if (status != B_OK)
		return status;

	fill_area_info(area, info, size);
	return B_OK;
}


status_t
_get_next_area_info(team_id team, ssize_t* cookie, area_info* info, size_t size)
{
	addr_t nextBase = *(addr_t*)cookie;

	// we're already through the list
	if (nextBase == (addr_t)-1)
		return B_ENTRY_NOT_FOUND;

	if (team == B_CURRENT_TEAM)
		team = team_get_current_team_id();

	AddressSpaceReadLocker locker(team);
	if (!locker.IsLocked())
		return B_BAD_TEAM_ID;

	VMArea* area = locker.AddressSpace()->FindClosestArea(nextBase, false);
	if (area == NULL) {
		nextBase = (addr_t)-1;
		return B_ENTRY_NOT_FOUND;
	}

	fill_area_info(area, info, size);
	*cookie = (ssize_t)(area->Base() + 1);

	return B_OK;
}


status_t
set_area_protection(area_id area, uint32 newProtection)
{
	return vm_set_area_protection(area, newProtection, true);
}


status_t
resize_area(area_id areaID, size_t newSize)
{
	return vm_resize_area(areaID, newSize, true);
}


/*!	Transfers the specified area to a new team. The caller must be the owner
	of the area.
*/
area_id
transfer_area(area_id id, void** _address, uint32 addressSpec, team_id target,
	bool kernel)
{
	area_info info;
	status_t status = get_area_info(id, &info);
	if (status != B_OK)
		return status;

	// enforce restrictions
	if (!kernel && (info.team != team_get_current_team_id()
			|| (info.protection & B_KERNEL_AREA) != 0)) {
		return B_NOT_ALLOWED;
	}

	if (!kernel) {
		// A jailed team may only transfer areas to teams in the same jail.
		Team* targetTeam = Team::Get(target);
		if (targetTeam == NULL)
			return B_BAD_TEAM_ID;
		BReference<Team> targetTeamReference(targetTeam, true);
		if (!team_is_visible(targetTeam))
			return B_BAD_TEAM_ID;

		// We need to mark the area cloneable so the following operations work.
		status = vm_set_area_protection(id,
			info.protection | B_CLONEABLE_AREA, kernel);
		if (status != B_OK)
			return status;
	}

	area_id clonedArea = vm_clone_area(target, info.name, _address,
		addressSpec, info.protection, REGION_NO_PRIVATE_MAP, id, kernel);
	if (clonedArea < 0) {
		// Don't leave the area cloneable by everyone.
		if (!kernel)
			vm_set_area_protection(id, info.protection, kernel);
		return clonedArea;
	}

	status = vm_delete_area(info.team, id, kernel);
	if (status != B_OK) {
		vm_delete_area(target, clonedArea, kernel);
		if (!kernel)
			vm_set_area_protection(id, info.protection, kernel);
		return status;
	}

	// Now we can reset the protection to whatever it was before.
	vm_set_area_protection(clonedArea, info.protection, kernel);

	// TODO: The clonedArea is B_SHARED_AREA, which is not really desired.

	return clonedArea;
}


extern "C" area_id
__map_physical_memory_haiku(const char* name, phys_addr_t physicalAddress,
	size_t numBytes, uint32 addressSpec, uint32 protection,
	void** _virtualAddress)
{
	return vm_map_physical_memory(VMAddressSpace::KernelID(), name,
		_virtualAddress, addressSpec, numBytes, protection, physicalAddress,
		false);
}


area_id
clone_area(const char* name, void** _address, uint32 addressSpec,
	uint32 protection, area_id source)
{
	if ((protection & B_KERNEL_PROTECTION) == 0)
		protection |= B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA;

	return vm_clone_area(VMAddressSpace::KernelID(), name, _address,
		addressSpec, protection, REGION_NO_PRIVATE_MAP, source, true);
}


area_id
create_area_etc(team_id team, const char* name, size_t size, uint32 lock,
	uint32 protection, uint32 flags, uint32 guardSize,
	const virtual_address_restrictions* virtualAddressRestrictions,
	const physical_address_restrictions* physicalAddressRestrictions,
	void** _address)
{
	return vm_create_anonymous_area(team, name, size, lock, protection, flags,
		guardSize, virtualAddressRestrictions, physicalAddressRestrictions,
		true, _address);
}


extern "C" area_id
__create_area_haiku(const char* name, void** _address, uint32 addressSpec,
	size_t size, uint32 lock, uint32 protection)
{
	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address = *_address;
	virtualRestrictions.address_specification = addressSpec;
	physical_address_restrictions physicalRestrictions = {};
	return vm_create_anonymous_area(VMAddressSpace::KernelID(), name, size,
		lock, protection, 0, 0, &virtualRestrictions, &physicalRestrictions,
		true, _address);
}


status_t
delete_area(area_id area)
{
	return vm_delete_area(VMAddressSpace::KernelID(), area, true);
}


//	#pragma mark - Userland syscalls


status_t
_user_reserve_address_range(addr_t* userAddress, uint32 addressSpec,
	addr_t size)
{
	// filter out some unavailable values (for userland)
	switch (addressSpec) {
		case B_ANY_KERNEL_ADDRESS:
		case B_ANY_KERNEL_BLOCK_ADDRESS:
			return B_BAD_VALUE;
	}

	addr_t address;

	if (!IS_USER_ADDRESS(userAddress)
		|| user_memcpy(&address, userAddress, sizeof(address)) != B_OK)
		return B_BAD_ADDRESS;

	status_t status = vm_reserve_address_range(
		VMAddressSpace::CurrentID(), (void**)&address, addressSpec, size,
		RESERVED_AVOID_BASE);
	if (status != B_OK)
		return status;

	if (user_memcpy(userAddress, &address, sizeof(address)) != B_OK) {
		vm_unreserve_address_range(VMAddressSpace::CurrentID(),
			(void*)address, size);
		return B_BAD_ADDRESS;
	}

	return B_OK;
}


status_t
_user_unreserve_address_range(addr_t address, addr_t size)
{
	return vm_unreserve_address_range(VMAddressSpace::CurrentID(),
		(void*)address, size);
}


area_id
_user_area_for(void* address)
{
	return vm_area_for((addr_t)address, false);
}


area_id
_user_find_area(const char* userName)
{
	char name[B_OS_NAME_LENGTH];

	if (!IS_USER_ADDRESS(userName)
		|| user_strlcpy(name, userName, B_OS_NAME_LENGTH) < B_OK)
		return B_BAD_ADDRESS;

	return find_area(name);
}


status_t
_user_get_area_info(area_id area, area_info* userInfo)
{
	if (!IS_USER_ADDRESS(userInfo))
		return B_BAD_ADDRESS;

	area_info info;
	status_t status = get_area_info(area, &info);
	if (status < B_OK)
		return status;

	if (geteuid() != 0) {
		if (info.team != team_get_current_team_id()) {
			if (team_geteuid(info.team) != geteuid())
				return B_NOT_ALLOWED;
		}

		info.protection &= B_USER_AREA_FLAGS;
	}

	if (user_memcpy(userInfo, &info, sizeof(area_info)) < B_OK)
		return B_BAD_ADDRESS;

	return status;
}


status_t
_user_get_next_area_info(team_id team, ssize_t* userCookie, area_info* userInfo)
{
	ssize_t cookie;

	if (!IS_USER_ADDRESS(userCookie)
		|| !IS_USER_ADDRESS(userInfo)
		|| user_memcpy(&cookie, userCookie, sizeof(ssize_t)) < B_OK)
		return B_BAD_ADDRESS;

	area_info info;
	status_t status = _get_next_area_info(team, &cookie, &info,
		sizeof(area_info));
	if (status != B_OK)
		return status;

	if (geteuid() != 0) {
		if (info.team != team_get_current_team_id()) {
			if (team_geteuid(info.team) != geteuid())
				return B_NOT_ALLOWED;
		}

		info.protection &= B_USER_AREA_FLAGS;
	}

	if (user_memcpy(userCookie, &cookie, sizeof(ssize_t)) < B_OK
		|| user_memcpy(userInfo, &info, sizeof(area_info)) < B_OK)
		return B_BAD_ADDRESS;

	return status;
}


status_t
_user_set_area_protection(area_id area, uint32 newProtection)
{
	if ((newProtection & ~(B_USER_PROTECTION | B_CLONEABLE_AREA)) != 0)
		return B_BAD_VALUE;

	return vm_set_area_protection(area, newProtection, false);
}


status_t
_user_resize_area(area_id area, size_t newSize)
{
	return vm_resize_area(area, newSize, false);
}


area_id
_user_transfer_area(area_id area, void** userAddress, uint32 addressSpec,
	team_id target)
{
	// filter out some unavailable values (for userland)
	switch (addressSpec) {
		case B_ANY_KERNEL_ADDRESS:
		case B_ANY_KERNEL_BLOCK_ADDRESS:
			return B_BAD_VALUE;
	}

	void* address;
	if (!IS_USER_ADDRESS(userAddress)
		|| user_memcpy(&address, userAddress, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	if (addressSpec == B_EXACT_ADDRESS && IS_KERNEL_ADDRESS(address))
		return B_BAD_VALUE;

	area_id newArea = transfer_area(area, &address, addressSpec, target, false);
	if (newArea < B_OK)
		return newArea;

	if (user_memcpy(userAddress, &address, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	return newArea;
}


area_id
_user_clone_area(const char* userName, void** userAddress, uint32 addressSpec,
	uint32 protection, area_id sourceArea)
{
	char name[B_OS_NAME_LENGTH];
	void* address;

	// filter out some unavailable values (for userland)
	switch (addressSpec) {
		case B_ANY_KERNEL_ADDRESS:
		case B_ANY_KERNEL_BLOCK_ADDRESS:
			return B_BAD_VALUE;
	}
	if ((protection & ~B_USER_AREA_FLAGS) != 0)
		return B_BAD_VALUE;

	if (!IS_USER_ADDRESS(userName)
		|| !IS_USER_ADDRESS(userAddress)
		|| user_strlcpy(name, userName, sizeof(name)) < B_OK
		|| user_memcpy(&address, userAddress, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	if (addressSpec == B_EXACT_ADDRESS && IS_KERNEL_ADDRESS(address))
		return B_BAD_VALUE;

	// Find out now if we can't return the address: once the area has been
	// cloned, it stays marked as shared.
	if (user_memcpy(userAddress, &address, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	area_id clonedArea = vm_clone_area(VMAddressSpace::CurrentID(), name,
		&address, addressSpec, protection, REGION_NO_PRIVATE_MAP, sourceArea,
		false);
	if (clonedArea < B_OK)
		return clonedArea;

	if (user_memcpy(userAddress, &address, sizeof(address)) < B_OK) {
		// delete_area() only deletes areas of the kernel
		vm_delete_area(VMAddressSpace::CurrentID(), clonedArea, false);
		return B_BAD_ADDRESS;
	}

	return clonedArea;
}


area_id
_user_create_area(const char* userName, void** userAddress, uint32 addressSpec,
	size_t size, uint32 lock, uint32 protection)
{
	char name[B_OS_NAME_LENGTH];
	void* address;

	// filter out some unavailable values (for userland)
	switch (addressSpec) {
		case B_ANY_KERNEL_ADDRESS:
		case B_ANY_KERNEL_BLOCK_ADDRESS:
			return B_BAD_VALUE;
	}
	if ((protection & ~B_USER_AREA_FLAGS) != 0)
		return B_BAD_VALUE;

	if (!IS_USER_ADDRESS(userName)
		|| !IS_USER_ADDRESS(userAddress)
		|| user_strlcpy(name, userName, sizeof(name)) < B_OK
		|| user_memcpy(&address, userAddress, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	if (addressSpec == B_EXACT_ADDRESS && IS_KERNEL_ADDRESS(address))
		return B_BAD_VALUE;

	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address = address;
	virtualRestrictions.address_specification = addressSpec;
	physical_address_restrictions physicalRestrictions = {};
	area_id area = vm_create_anonymous_area(VMAddressSpace::CurrentID(), name,
		size, lock, protection, 0, 0, &virtualRestrictions,
		&physicalRestrictions, false, &address);

	if (area >= B_OK
		&& user_memcpy(userAddress, &address, sizeof(address)) < B_OK) {
		// delete_area() only deletes areas of the kernel
		vm_delete_area(VMAddressSpace::CurrentID(), area, false);
		return B_BAD_ADDRESS;
	}

	return area;
}


status_t
_user_delete_area(area_id area)
{
	// Unlike the BeOS implementation, you can now only delete areas
	// that you have created yourself from userland.
	// The documentation to delete_area() explicitly states that this
	// will be restricted in the future, and so it will.
	return vm_delete_area(VMAddressSpace::CurrentID(), area, false);
}


// TODO: create a BeOS style call for this!

area_id
_user_map_file(const char* userName, void** userAddress, uint32 addressSpec,
	size_t size, uint32 protection, uint32 mapping, bool unmapAddressRange,
	int fd, off_t offset)
{
	char name[B_OS_NAME_LENGTH];
	void* address;
	area_id area;

	if ((protection & ~B_USER_AREA_FLAGS) != 0)
		return B_BAD_VALUE;
	if (mapping != REGION_PRIVATE_MAP && mapping != REGION_NO_PRIVATE_MAP)
		return B_BAD_VALUE;

	if (!IS_USER_ADDRESS(userName) || !IS_USER_ADDRESS(userAddress)
		|| user_strlcpy(name, userName, B_OS_NAME_LENGTH) < B_OK
		|| user_memcpy(&address, userAddress, sizeof(address)) < B_OK)
		return B_BAD_ADDRESS;

	if (addressSpec == B_EXACT_ADDRESS) {
		if ((addr_t)address + size < (addr_t)address
				|| (addr_t)address % B_PAGE_SIZE != 0) {
			return B_BAD_VALUE;
		}
		if (!IS_USER_ADDRESS(address)
				|| !IS_USER_ADDRESS((addr_t)address + size - 1)) {
			return B_BAD_ADDRESS;
		}
	}

	area = _vm_map_file(VMAddressSpace::CurrentID(), name, &address,
		addressSpec, size, protection, mapping, unmapAddressRange, fd, offset,
		false);
	if (area < B_OK)
		return area;

	if (user_memcpy(userAddress, &address, sizeof(address)) < B_OK) {
		vm_delete_area(VMAddressSpace::CurrentID(), area, false);
		return B_BAD_ADDRESS;
	}

	return area;
}


status_t
_user_unmap_memory(void* _address, size_t size)
{
	addr_t address = (addr_t)_address;

	// check params
	if (size == 0 || (addr_t)address + size < (addr_t)address
		|| (addr_t)address % B_PAGE_SIZE != 0) {
		return B_BAD_VALUE;
	}

	if (!IS_USER_ADDRESS(address)
		|| !IS_USER_ADDRESS((addr_t)address + size - 1)) {
		return B_BAD_ADDRESS;
	}

	// Write lock the address space and ensure the address range is not wired.
	AddressSpaceWriteLocker locker;
	do {
		status_t status = locker.SetTo(team_get_current_team_id());
		if (status != B_OK)
			return status;
	} while (wait_if_address_range_is_wired(locker.AddressSpace(), address,
			size, &locker));

	// unmap
	return vm_unmap_address_range(locker.AddressSpace(), address, size, false);
}


status_t
_user_set_memory_protection(void* _address, size_t size, uint32 protection)
{
	// the flags allowed for this call
	const uint32 userProtectionMask = B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA;
	const uint32 protectionMask
		= userProtectionMask | B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_KERNEL_EXECUTE_AREA;

	// check address range
	addr_t address = (addr_t)_address;
	size = PAGE_ALIGN(size);

	if ((address % B_PAGE_SIZE) != 0)
		return B_BAD_VALUE;
	if (!is_user_address_range(_address, size)) {
		// weird error code required by POSIX
		return ENOMEM;
	}

	if ((protection & ~userProtectionMask) != 0)
		return B_BAD_VALUE;

	team_id team = team_get_current_team_id();
	status_t status = check_protection(team, &protection);
	if (status != B_OK)
		return status;

	// We need to write lock the address space, since we're going to play with
	// the areas. Also make sure that none of the areas is wired and that we're
	// actually allowed to change the protection.
	AddressSpaceWriteLocker locker;

	bool restart;
	do {
		restart = false;

		status_t status = locker.SetTo(team);
		if (status != B_OK)
			return status;

		// First round: Check whether the whole range is covered by areas and we
		// are allowed to modify them.
		addr_t currentAddress = address;
		size_t sizeLeft = size;
		while (sizeLeft > 0) {
			VMArea* area = locker.AddressSpace()->LookupArea(currentAddress);
			if (area == NULL)
				return B_NO_MEMORY;

			if ((area->protection & B_KERNEL_AREA) != 0)
				return B_NOT_ALLOWED;
			if (area->protection_max != 0
				&& (protection & area->protection_max) != (protection & B_USER_PROTECTION)) {
				return B_NOT_ALLOWED;
			}

			addr_t offset = currentAddress - area->Base();
			size_t rangeSize = min_c(area->Size() - offset, sizeLeft);

			AreaCacheLocker cacheLocker(area);
			VMCache* cache = cacheLocker.Get();

			if (!cache->consumers.IsEmpty()) {
				// We need to make the area copy-on-write.
				// Unlock, then reacquire locks using MultiLocker.
				area_id areaId = area->id;
				addr_t areaBase = area->Base();
				size_t areaSize = area->Size();
				cacheLocker.Unlock();
				locker.Unlock();

				MultiAddressSpaceLocker multiLocker;
				status = multiLocker.AddAreaCacheAndLock(areaId, false, false, area, &cache);
				if (status != B_OK)
					return status;
				cacheLocker.SetTo(cache, true);

				if (area->Base() != areaBase || area->Size() != areaSize) {
					restart = true;
					break;
				}

				for (VMArea* otherArea = cache->areas.First(); otherArea != NULL;
						otherArea = cache->areas.GetNext(otherArea)) {
					if (wait_if_area_is_wired(otherArea, &multiLocker, &cacheLocker)) {
						restart = true;
						break;
					}
				}
				if (restart)
					break;

				status = vm_copy_on_write_area(cache, NULL);
				if (status != B_OK)
					return status;

				// since we unlocked, we have to restart
				restart = true;
				break;
			} else {
				if (wait_if_area_range_is_wired(area, currentAddress, rangeSize,
						&locker, &cacheLocker)) {
					restart = true;
					break;
				}
				cacheLocker.Unlock();
			}

			currentAddress += rangeSize;
			sizeLeft -= rangeSize;
		}
	} while (restart);

	// Second round: If the protections differ from that of the area, create a
	// page protection array and re-map mapped pages.
	VMTranslationMap* map = locker.AddressSpace()->TranslationMap();
	addr_t currentAddress = address;
	size_t sizeLeft = size;
	while (sizeLeft > 0) {
		VMArea* area = locker.AddressSpace()->LookupArea(currentAddress);
		if (area == NULL)
			return B_NO_MEMORY;

		addr_t offset = currentAddress - area->Base();
		size_t rangeSize = min_c(area->Size() - offset, sizeLeft);

		currentAddress += rangeSize;
		sizeLeft -= rangeSize;

		if (area->page_protections == NULL) {
			// only compare the masked protection
			if ((area->protection & protectionMask) == protection)
				continue;

			if (offset == 0 && rangeSize == area->Size()) {
				// The whole area is covered: don't allocate page_protections.
				// (area->protection will be updated later on.)
			} else {
				status_t status = allocate_area_page_protections(area);
				if (status != B_OK)
					return status;
			}
		}

		const uint8 userProtection
			= protection & (B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA);

		// Allocate before locking the cache, so waiting for memory does not
		// block this cache. The write-locked address space keeps others out.
		if (area->page_protections != NULL) {
			status_t status = area->page_protections->PrepareSet(
				area->Base() + offset, rangeSize, userProtection,
				area_page_protections_allocation_flags(area));
			if (status != B_OK)
				return status;
		}

		VMCache* topCache = vm_area_get_locked_cache(area);
		AreaCacheLocker cacheLocker(topCache);

		// Adjust the committed size, if necessary.
		if (is_area_only_cache_user(area) && !topCache->CanOvercommit()) {
			uint8 commitProtection = B_WRITE_AREA;
			if (topCache->source == NULL)
				commitProtection |= B_READ_AREA;
			const bool newNeedsCommitment = (protection & commitProtection) != 0;

			ssize_t commitmentChange = 0;
			const off_t areaCacheBase = area->Base() - area->cache_offset;
			for (addr_t pageAddress = area->Base() + offset;
					pageAddress < currentAddress; pageAddress += B_PAGE_SIZE) {
				const off_t cacheOffset = pageAddress - areaCacheBase;
				if (topCache->LookupPage(cacheOffset) != NULL
						|| topCache->StoreHasPage(cacheOffset)) {
					// This page should already be accounted for in the commitment.
					continue;
				}

				const bool nowNeedsCommitment
					= (get_area_page_protection(area, pageAddress) & commitProtection) != 0;

				if (newNeedsCommitment && !nowNeedsCommitment)
					commitmentChange += B_PAGE_SIZE;
				else if (!newNeedsCommitment && nowNeedsCommitment)
					commitmentChange -= B_PAGE_SIZE;
			}

			if (commitmentChange != 0) {
				off_t newCommitment = topCache->Commitment() + commitmentChange;
				const ssize_t topCacheSize = topCache->virtual_end - topCache->virtual_base;
				if (newCommitment > topCacheSize) {
					// This should only happen in the case where this process fork()ed,
					// duplicating the commitment, and then the child exited, resulting
					// in the commitments being merged along with the caches.
					KDEBUG_ONLY(dprintf("set_memory_protection(area %d): new commitment "
						"greater than cache size, recomputing\n", area->id));
					newCommitment = (compute_area_page_commitment(area) * B_PAGE_SIZE)
						+ commitmentChange;
					newCommitment += count_cache_pages_outside_area(area)
						* B_PAGE_SIZE;
				}
				status_t status = topCache->Commit(newCommitment, VM_PRIORITY_USER);
				if (status != B_OK)
					return status;
			}
		}

		if (area->page_protections == NULL) {
			// keep the non-page-protection flags
			area->protection = (area->protection & ~protectionMask) | protection;
		}

		if (area->page_protections != NULL) {
			ASSERT(offset <= area->Size()
				&& rangeSize <= area->Size() - offset);
			area->page_protections->Set(area->Base() + offset, rangeSize,
				userProtection);
		}

		map->Lock();
		for (addr_t pageAddress = area->Base() + offset;
				pageAddress < currentAddress; pageAddress += B_PAGE_SIZE) {
			phys_addr_t physicalAddress;
			uint32 flags;

			status_t error = map->Query(pageAddress, &physicalAddress, &flags);
			if (error != B_OK || (flags & PAGE_PRESENT) == 0)
				continue;

			vm_page* page = vm_lookup_page(physicalAddress / B_PAGE_SIZE);
			if (page == NULL) {
				panic("area %p looking up page failed for pa %#" B_PRIxPHYSADDR
					"\n", area, physicalAddress);
				map->Unlock();
				return B_ERROR;
			}

			// If the page is in the topmost cache, we can change all protections.
			// Otherwise, we change only non-write protections. The fault handler will
			// take care of copying pages as needed.
			if (page->Cache() == topCache) {
				map->ProtectPage(area, pageAddress, protection);
			} else {
				map->ProtectPage(area, pageAddress,
					protection & ~(B_WRITE_AREA | B_KERNEL_WRITE_AREA));
			}
		}
		map->Unlock();
	}

	return B_OK;
}


status_t
_user_sync_memory(void* _address, size_t size, uint32 flags)
{
	addr_t address = (addr_t)_address;
	size = PAGE_ALIGN(size);

	// check params
	if ((address % B_PAGE_SIZE) != 0)
		return B_BAD_VALUE;
	if (!is_user_address_range(_address, size)) {
		// weird error code required by POSIX
		return ENOMEM;
	}

	bool writeSync = (flags & MS_SYNC) != 0;
	bool writeAsync = (flags & MS_ASYNC) != 0;
	if (writeSync && writeAsync)
		return B_BAD_VALUE;

	if (size == 0 || (!writeSync && !writeAsync))
		return B_OK;

	// iterate through the range and sync all concerned areas
	while (size > 0) {
		// read lock the address space
		AddressSpaceReadLocker locker;
		status_t error = locker.SetTo(team_get_current_team_id());
		if (error != B_OK)
			return error;

		// get the first area
		VMArea* area = locker.AddressSpace()->LookupArea(address);
		if (area == NULL)
			return B_NO_MEMORY;

		addr_t offset = address - area->Base();
		size_t rangeSize = min_c(area->Size() - offset, size);
		offset += area->cache_offset;

		// lock the cache
		AreaCacheLocker cacheLocker(area);
		if (!cacheLocker)
			return B_BAD_VALUE;
		VMCache* cache = area->cache;

		locker.Unlock();

		addr_t firstPage = offset >> PAGE_SHIFT;
		addr_t endPage = firstPage + (rangeSize >> PAGE_SHIFT);

		// write the pages
		if (cache->type == CACHE_TYPE_VNODE) {
			if (writeSync) {
				// synchronous
				error = vm_page_write_modified_page_range(cache, firstPage,
					endPage);
				if (error != B_OK)
					return error;
			} else {
				// asynchronous
				vm_page_schedule_write_page_range(cache, firstPage, endPage);
				// TODO: This is probably not quite what is supposed to happen.
				// Especially when a lot has to be written, it might take ages
				// until it really hits the disk.
			}
		}

		address += rangeSize;
		size -= rangeSize;
	}

	// NOTE: If I understand it correctly the purpose of MS_INVALIDATE is to
	// synchronize multiple mappings of the same file. In our VM they never get
	// out of sync, though, so we don't have to do anything.

	return B_OK;
}


/*!	Implements MADV_DONTNEED (Linux semantics): private anonymous memory reads
	back as zeroes, private file mappings show the file content again, shared
	mappings are left untouched.
	The area's own pages are discarded. Where an anonymous source cache holds
	the page, because the memory is shared copy-on-write with a fork()ed team,
	a new page is inserted into the area's cache instead: zeroes, or the file
	content for private file mappings. The new pages aren't mapped; the next
	access faults them in with the page's protection. Unlike on Linux, the
	file content is copied now: later changes to the file don't show in these
	pages. While the memory is shared with a child, this doesn't free memory,
	but replaces shared pages by private ones.
	Each page is discarded and replaced in one go with the address space write
	locked, so that no fault can copy the old page in between.
	Areas whose cache others use (MAP_SHARED, cloned), and areas whose
	protection_max doesn't allow writing, are left alone. Locked
	areas (any wiring but \c B_NO_LOCK) fail with \c B_BAD_VALUE, like locked
	memory does on Linux, as does a read-only area that was fork()ed with
	wired pages, which can't be separated from the child's copy. Areas before
	the failing one in the range have been handled already, as on Linux.
	Must be called without any locks held.
	\return \c B_NO_MEMORY, if no memory could be committed for a page, the
		error of reading the file, \c B_BAD_VALUE, or \c B_OK.
*/
static status_t
dontneed_address_range(team_id team, addr_t address, addr_t size)
{
	// bound the work done with the locks held
	const addr_t kChunkSize = 128 * B_PAGE_SIZE;
	const addr_t end = address + size;
	vm_page_reservation reservation = {};
	status_t status = B_OK;

	while (address < end && status == B_OK) {
		AddressSpaceWriteLocker locker;
		status = locker.SetTo(team);
		if (status != B_OK)
			break;
		if (wait_if_address_range_is_wired(locker.AddressSpace(), address,
				end - address, &locker)) {
			continue;
		}

		VMArea* area = locker.AddressSpace()->GetAreaRangeIterator(address,
			end - address).Next();
		if (area == NULL)
			break;
		const addr_t areaEnd = area->Base() + area->Size();
		const addr_t start = std::max(address, area->Base());
		const addr_t chunkEnd = std::min(std::min(end, start + kChunkSize),
			areaEnd);
		if (area->wiring != B_NO_LOCK) {
			// locked memory, like on Linux
			status = B_BAD_VALUE;
			break;
		}

		// Like discard_area_range(): memory the team may never write is left
		// alone, as are shared mappings.
		if ((area->protection & B_SHARED_AREA) != 0
			|| (area->protection_max != 0
				&& (area->protection_max & B_WRITE_AREA) == 0)) {
			address = areaEnd;
			continue;
		}

		VMCache* cache = vm_area_get_locked_cache(area);
		VMCacheChainLocker cacheChainLocker(cache);
		if (cache->type != CACHE_TYPE_RAM || cache->areas.First() != area
			|| VMArea::CacheList::GetNext(area) != NULL) {
			// MAP_SHARED file mappings, cloned areas
			address = areaEnd;
			continue;
		}
		if (!cache->consumers.IsEmpty()) {
			// fork() leaves the cache of a read-only area as the source of
			// the child's copy. Put a new cache on top of it for the area,
			// like fork() does for writable areas.
			status = cache->WiredPagesCount() == 0
				? vm_copy_on_write_area(cache, NULL) : B_BAD_VALUE;
			continue;
		}

		cacheChainLocker.LockAllSourceCaches();
		VMCache* fileCache = cache->source;
		while (fileCache != NULL && fileCache->type == CACHE_TYPE_RAM)
			fileCache = fileCache->source;
		// other kinds of caches below are left as they are
		const bool canReplace = fileCache == NULL
			|| fileCache->type == CACHE_TYPE_VNODE;

		// reserve the pages before locking the caches, like vm_soft_fault()
		uint32 newPages = 0;
		for (addr_t pageAddress = start; canReplace && pageAddress < chunkEnd;
				pageAddress += B_PAGE_SIZE) {
			if (is_page_in_anonymous_source(cache, fileCache,
					pageAddress - area->Base() + area->cache_offset)) {
				newPages++;
			}
		}
		if (reservation.count < newPages) {
			cacheChainLocker.Unlock();
			locker.Unlock();
			vm_page_unreserve_pages(&reservation);
			// up to a chunk: more than a killed thread may take from the
			// reserve, so let it die instead of waiting
			if (!vm_page_reserve_pages_killable(&reservation, newPages,
					VM_PRIORITY_USER)) {
				status = B_INTERRUPTED;
				break;
			}
			continue;
		}

		address = chunkEnd;
		for (addr_t pageAddress = start; pageAddress < chunkEnd;
				pageAddress += B_PAGE_SIZE) {
			const off_t offset
				= pageAddress - area->Base() + area->cache_offset;
			vm_page* page = cache->LookupPage(offset);
			VMCache* busyCache = page != NULL && page->busy ? cache : NULL;

			bool replace = canReplace
				&& is_page_in_anonymous_source(cache, fileCache, offset);
			vm_page* filePage = NULL;
			if (replace && fileCache != NULL) {
				filePage = fileCache->LookupPage(offset);
				if (busyCache == NULL && filePage != NULL && filePage->busy) {
					busyCache = fileCache;
					page = filePage;
				}
			}

			// The page mapped is ours or a source's mapped read-only.
			vm_page* mappedPage = NULL;
			VMTranslationMap* map = locker.AddressSpace()->TranslationMap();
			map->Lock();
			phys_addr_t physicalAddress;
			uint32 flags;
			if (map->Query(pageAddress, &physicalAddress, &flags) == B_OK
				&& (flags & PAGE_PRESENT) != 0) {
				mappedPage = vm_lookup_page(physicalAddress / B_PAGE_SIZE);
			}
			map->Unlock();
			if (busyCache == NULL && mappedPage != NULL && mappedPage->busy) {
				busyCache = mappedPage->Cache();
				page = mappedPage;
			}

			if (busyCache != NULL) {
				// wait for the page and retry, as fault_get_page() does
				cacheChainLocker.Unlock(busyCache);
				locker.Unlock();
				busyCache->ReleaseRefLocked();
				busyCache->WaitForPageEvents(page, PAGE_EVENT_NOT_BUSY, false);
				address = pageAddress;
				break;
			}

			// Like compute_area_page_commitment(), a non-overcommitting cache
			// only commits the pages present (in memory or swap) at offsets
			// that aren't writable (or readable, without a source).
			const uint32 commitProtection
				= B_WRITE_AREA | (cache->source == NULL ? B_READ_AREA : 0);
			const bool pageCounted = !cache->CanOvercommit()
				&& (get_area_page_protection(area, pageAddress)
					& commitProtection) == 0;
			const bool hadPage = page != NULL || cache->StoreHasPage(offset);

			// Commit memory for the new page before discarding the old one,
			// so that a failure leaves the private page in place. Fault()
			// commits for overcommitting caches and checks guard pages.
			if (replace) {
				status = cache->Fault(locker.AddressSpace(), offset);
				if (status == B_BAD_ADDRESS)
					replace = false;
				else if (status != B_BAD_HANDLER)
					break;
				status = B_OK;
			}
			// fork() and vm_copy_on_write_area() give the new top cache the
			// old commitment, which also counts the pages its source holds
			// now. A commitment of the cache's size covers every page.
			if (replace && !cache->CanOvercommit()
				&& cache->Commitment()
					< cache->virtual_end - cache->virtual_base
				&& (pageCounted ? !hadPage
					: cache->Commitment() < (off_t)(cache->page_count
						- (page != NULL ? 1 : 0) + 1) * B_PAGE_SIZE)) {
				status = cache->Commit(cache->Commitment() + B_PAGE_SIZE,
					VM_PRIORITY_USER);
				if (status != B_OK)
					break;
			}

			if (mappedPage != NULL) {
				// like vm_soft_fault(): unmapping may change the page's state
				DEBUG_PAGE_ACCESS_START(mappedPage);
				unmap_page(area, pageAddress);
				DEBUG_PAGE_ACCESS_END(mappedPage);
			}
			if (hadPage)
				cache->Discard(offset, B_PAGE_SIZE);
				// doesn't unlock: the page isn't busy

			if (!replace) {
				if (hadPage && pageCounted) {
					cache->Commit(cache->Commitment() - B_PAGE_SIZE,
						VM_PRIORITY_USER);
				}
				continue;
			}
			if (hadPage && cache->CanOvercommit()) {
				// Discard() gave the page's commitment back.
				// shortcut: if this fails, the page shows the source content
				// instead of the old private one; commit before Discard() if
				// that matters.
				status = cache->Fault(locker.AddressSpace(), offset);
				if (status != B_BAD_HANDLER)
					break;
				status = B_OK;
			}

			const bool readFile = fileCache != NULL && filePage == NULL
				&& fileCache->StoreHasPage(offset);
			page = vm_page_allocate_page(&reservation,
				PAGE_STATE_ACTIVE
					| (readFile ? VM_PAGE_ALLOC_BUSY
						: filePage == NULL ? VM_PAGE_ALLOC_CLEAR : 0));
			if (filePage != NULL) {
				vm_memcpy_physical_page(
					page->physical_page_number * B_PAGE_SIZE,
					filePage->physical_page_number * B_PAGE_SIZE);
			}
			// An unmodified page of a temporary cache may be stolen, which
			// would let the source page show again.
			page->modified = true;
			cache->InsertPage(page, offset);
			DEBUG_PAGE_ACCESS_END(page);
			if (!readFile)
				continue;

			// Read the file into the busy page with everything unlocked, as
			// fault_get_page() does. A fault on it waits until it's done.
			cache->AcquireRefLocked();
			fileCache->AcquireRefLocked();
			cacheChainLocker.Unlock();
			locker.Unlock();

			generic_io_vec vec;
			vec.base = (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;
			generic_size_t bytesRead = vec.length = B_PAGE_SIZE;
			status = fileCache->Read(offset, &vec, 1, B_PHYSICAL_IO_REQUEST,
				&bytesRead);
			fileCache->ReleaseRef();

			cache->Lock();
			DEBUG_PAGE_ACCESS_START(page);
			if (status != B_OK) {
				page->modified = false;
				cache->NotifyPageEvents(page, PAGE_EVENT_NOT_BUSY);
				cache->RemovePage(page);
				vm_page_free_etc(cache, page, &reservation);
				// Keep the commitment: it covered the page, so it covers the
				// offset, whatever changed while unlocked. An overcommitting
				// cache uses the surplus for its next fault.
			} else {
				cache->MarkPageUnbusy(page);
				DEBUG_PAGE_ACCESS_END(page);
			}
			cache->ReleaseRefAndUnlock();

			address = pageAddress + B_PAGE_SIZE;
			break;
		}
	}

	vm_page_unreserve_pages(&reservation);
	return status;
}


status_t
_user_memory_advice(void* _address, size_t size, uint32 advice)
{
	addr_t address = (addr_t)_address;
	if ((address % B_PAGE_SIZE) != 0)
		return B_BAD_VALUE;

	size = PAGE_ALIGN(size);
	if (!is_user_address_range(_address, size)) {
		// weird error code required by POSIX
		return B_NO_MEMORY;
	}

	switch (advice) {
		case MADV_NORMAL:
		case MADV_SEQUENTIAL:
		case MADV_RANDOM:
			break;

		case MADV_WILLNEED:
			populate_address_range(team_get_current_team_id(), address, size);
			break;

		case MADV_DONTNEED:
			return dontneed_address_range(team_get_current_team_id(), address,
				size);

		case MADV_FREE:
		{
			AddressSpaceWriteLocker locker;
			do {
				status_t status = locker.SetTo(team_get_current_team_id());
				if (status != B_OK)
					return status;
			} while (wait_if_address_range_is_wired(locker.AddressSpace(),
					address, size, &locker));

			discard_address_range(locker.AddressSpace(), address, size, false);
			break;
		}

		default:
			return B_BAD_VALUE;
	}

	return B_OK;
}


status_t
_user_get_memory_properties(team_id teamID, const void* address,
	uint32* _protected, uint32* _lock)
{
	if (!IS_USER_ADDRESS(_protected) || !IS_USER_ADDRESS(_lock))
		return B_BAD_ADDRESS;

	if (teamID != B_CURRENT_TEAM && teamID != team_get_current_team_id()
			&& geteuid() != 0)
		return B_NOT_ALLOWED;

	AddressSpaceReadLocker locker;
	status_t error = locker.SetTo(teamID);
	if (error != B_OK)
		return error;

	VMArea* area = locker.AddressSpace()->LookupArea((addr_t)address);
	if (area == NULL)
		return B_NO_MEMORY;

	// The userland address need not be page-aligned; protections are per page.
	uint32 protection = get_area_page_protection(area,
		ROUNDDOWN((addr_t)address, B_PAGE_SIZE));
	uint32 wiring = area->wiring;

	locker.Unlock();

	error = user_memcpy(_protected, &protection, sizeof(protection));
	if (error != B_OK)
		return error;

	error = user_memcpy(_lock, &wiring, sizeof(wiring));

	return error;
}


static status_t
user_set_memory_swappable(const void* _address, size_t size, bool swappable)
{
#if ENABLE_SWAP_SUPPORT
	// check address range
	addr_t address = (addr_t)_address;
	size = PAGE_ALIGN(size);

	if ((address % B_PAGE_SIZE) != 0)
		return EINVAL;
	if (!is_user_address_range(_address, size))
		return EINVAL;

	const addr_t endAddress = address + size;

	// Only anonymous caches can be affected (see below). Check that before
	// wiring the range: otherwise lock_memory_etc() wires pages of a file
	// cache only for this to fail with EINVAL, and a truncate of the file
	// meanwhile would free a page that is still wired
	// (VMCache::_FreePageRange()). A private file mapping passes this
	// check, as its top cache is anonymous; see below for how it is wired.
	{
		AddressSpaceReadLocker addressSpaceLocker;
		status_t error = addressSpaceLocker.SetTo(team_get_current_team_id());
		if (error != B_OK)
			return error;
		VMAddressSpace* addressSpace = addressSpaceLocker.AddressSpace();

		for (addr_t nextAddress = address; nextAddress != endAddress;) {
			VMArea* area = addressSpace->LookupArea(nextAddress);
			if (area == NULL)
				return B_BAD_ADDRESS;
			nextAddress = std::min(endAddress, area->Base() + area->Size());

			VMCache* cache = vm_area_get_locked_cache(area);
			const bool anonymous
				= dynamic_cast<VMAnonymousNoSwapCache*>(cache) != NULL
					|| dynamic_cast<VMAnonymousCache*>(cache) != NULL;
			vm_area_put_locked_cache(cache);
			if (!anonymous)
				return EINVAL;
		}
	}

	// One area at a time: mlock() wires the area's part of the range only to
	// fault its pages in, then marks them in the area's own (top) cache.
	// An area with a source cache is a private mapping (copy-on-write):
	// wiring it for reading would wire pages of the caches below, such as a
	// file's, and a truncate of the file would then free a page that is still
	// wired. So such an area is wired for writing, which copies the pages into
	// its own cache first (Linux's mlock() does the same), or not at all if
	// it can't be written; munlock() needs no wiring.
	status_t error = B_OK;
	addr_t nextAddress = address;
	while (nextAddress != endAddress) {
		const addr_t areaStart = nextAddress;
		addr_t areaEnd;
		bool wire = !swappable;
		uint32 wireFlags = 0;

		{
			AddressSpaceReadLocker addressSpaceLocker;
			error = addressSpaceLocker.SetTo(team_get_current_team_id());
			if (error != B_OK)
				break;
			VMArea* area
				= addressSpaceLocker.AddressSpace()->LookupArea(areaStart);
			if (area == NULL) {
				error = B_BAD_ADDRESS;
				break;
			}
			areaEnd = std::min(endAddress, area->Base() + area->Size());

			VMCache* cache = vm_area_get_locked_cache(area);
			if (cache->source != NULL) {
				if ((area->protection & B_WRITE_AREA) != 0
					&& area->page_protections == NULL) {
					wireFlags = B_READ_DEVICE;
				} else
					wire = false;
			}
			vm_area_put_locked_cache(cache);
		}

		if (wire) {
			error = lock_memory_etc(B_CURRENT_TEAM, (void*)areaStart,
				areaEnd - areaStart, wireFlags);
			if (error != B_OK)
				break;
		}

		{
			// The areas may have changed while we didn't hold the lock: the
			// one at areaStart may have been split, shrunk or replaced. So
			// visit every area that now lies in [areaStart, areaEnd).
			AddressSpaceReadLocker addressSpaceLocker;
			error = addressSpaceLocker.SetTo(team_get_current_team_id());
			addr_t position = areaStart;
			while (error == B_OK && position != areaEnd) {
				VMArea* area
					= addressSpaceLocker.AddressSpace()->LookupArea(position);
				if (area == NULL) {
					error = B_BAD_ADDRESS;
					break;
				}
				const addr_t end = std::min(areaEnd,
					area->Base() + area->Size());

				VMCacheChainLocker cacheChainLocker(
					vm_area_get_locked_cache(area));
				VMAnonymousCache* anonCache = NULL;
				if (dynamic_cast<VMAnonymousNoSwapCache*>(area->cache)
						!= NULL) {
					// This memory will aready never be swapped. Nothing to do.
				} else if ((anonCache
						= dynamic_cast<VMAnonymousCache*>(area->cache))
							!= NULL) {
					error = anonCache->SetCanSwapPages(
						position - area->Base(), end - position, swappable);
				} else {
					// Some other cache type? We cannot affect anything here.
					error = EINVAL;
				}

				position = end;
			}
		}

		if (wire) {
			unlock_memory_etc(B_CURRENT_TEAM, (void*)areaStart,
				areaEnd - areaStart, wireFlags);
		}
		if (error != B_OK)
			break;

		nextAddress = areaEnd;
	}

	return error;
#else
	// No swap support? Nothing to do.
	return B_OK;
#endif
}


status_t
_user_mlock(const void* _address, size_t size)
{
	return user_set_memory_swappable(_address, size, false);
}


status_t
_user_munlock(const void* _address, size_t size)
{
	// TODO: B_SHARED_AREAs need to be handled a bit differently:
	// if multiple clones of an area had mlock() called on them,
	// munlock() must also be called on all of them to actually unlock.
	// (At present, the first munlock() will unlock all.)
	// TODO: fork() should automatically unlock memory in the child.
	return user_set_memory_swappable(_address, size, true);
}


// #pragma mark -- compatibility


#if defined(__i386__) && B_HAIKU_PHYSICAL_BITS > 32


struct physical_entry_beos {
	uint32	address;
	uint32	size;
};


/*!	The physical_entry structure has changed. We need to translate it to the
	old one.
*/
extern "C" int32
__get_memory_map_beos(const void* _address, size_t numBytes,
	physical_entry_beos* table, int32 numEntries)
{
	if (numEntries <= 0)
		return B_BAD_VALUE;

	const uint8* address = (const uint8*)_address;

	int32 count = 0;
	while (numBytes > 0 && count < numEntries) {
		physical_entry entry;
		status_t result = __get_memory_map_haiku(address, numBytes, &entry, 1);
		if (result < 0) {
			if (result != B_BUFFER_OVERFLOW)
				return result;
		}

		if (entry.address >= (phys_addr_t)1 << 32) {
			panic("get_memory_map(): Address is greater 4 GB!");
			return B_ERROR;
		}

		table[count].address = entry.address;
		table[count++].size = entry.size;

		address += entry.size;
		numBytes -= entry.size;
	}

	// null-terminate the table, if possible
	if (count < numEntries) {
		table[count].address = 0;
		table[count].size = 0;
	}

	return B_OK;
}


/*!	The type of the \a physicalAddress parameter has changed from void* to
	phys_addr_t.
*/
extern "C" area_id
__map_physical_memory_beos(const char* name, void* physicalAddress,
	size_t numBytes, uint32 addressSpec, uint32 protection,
	void** _virtualAddress)
{
	return __map_physical_memory_haiku(name, (addr_t)physicalAddress, numBytes,
		addressSpec, protection, _virtualAddress);
}


/*! The caller might not be able to deal with physical addresses >= 4 GB, so
	we meddle with the \a lock parameter to force 32 bit.
*/
extern "C" area_id
__create_area_beos(const char* name, void** _address, uint32 addressSpec,
	size_t size, uint32 lock, uint32 protection)
{
	switch (lock) {
		case B_NO_LOCK:
			break;
		case B_FULL_LOCK:
		case B_LAZY_LOCK:
			lock = B_32_BIT_FULL_LOCK;
			break;
		case B_CONTIGUOUS:
			lock = B_32_BIT_CONTIGUOUS;
			break;
	}

	return __create_area_haiku(name, _address, addressSpec, size, lock,
		protection);
}


DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__get_memory_map_beos", "get_memory_map@",
	"BASE");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__map_physical_memory_beos",
	"map_physical_memory@", "BASE");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__create_area_beos", "create_area@",
	"BASE");

DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__get_memory_map_haiku",
	"get_memory_map@@", "1_ALPHA3");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__map_physical_memory_haiku",
	"map_physical_memory@@", "1_ALPHA3");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__create_area_haiku", "create_area@@",
	"1_ALPHA3");


#else


DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__get_memory_map_haiku",
	"get_memory_map@@", "BASE");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__map_physical_memory_haiku",
	"map_physical_memory@@", "BASE");
DEFINE_LIBROOT_KERNEL_SYMBOL_VERSION("__create_area_haiku", "create_area@@",
	"BASE");


#endif	// defined(__i386__) && B_HAIKU_PHYSICAL_BITS > 32
