/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Buffer objects: areas of locked RAM with a range of the GPU's address
	space, their handles, and the CPU cache maintenance of the cacheable
	ones.
*/


#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <vm/vm.h>

#include "v3d_mmu.h"
#include "v3d_private.h"


static const size_t kMaxBufferSize = 512u << 20;


// #pragma mark - CPU caches


static inline size_t
data_cache_line_size()
{
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return (size_t)4 << ((ctr >> 16) & 0xf);
}


/*!	Cleans and invalidates (or only invalidates) the data cache lines of
	[start, end) to the point of coherency, where the GPU sees memory. The
	caller completes the maintenance with a barrier.
*/
void
v3d_sync_cache_lines(addr_t start, addr_t end, bool invalidateOnly)
{
	size_t lineSize = data_cache_line_size();
	for (addr_t line = ROUNDDOWN(start, lineSize); line < end;
			line += lineSize) {
		if (invalidateOnly)
			asm volatile("dc ivac, %0" : : "r"(line) : "memory");
		else
			asm volatile("dc civac, %0" : : "r"(line) : "memory");
	}
}


void
v3d_sync_cache_range(v3d_bo* buffer, size_t from, size_t to,
	bool invalidateOnly)
{
	addr_t base = (addr_t)buffer->address;
	v3d_sync_cache_lines(base + from, base + std::min(to, buffer->size),
		invalidateOnly);
	memory_full_barrier();
}


/*!	Before a job: writes back what the CPU wrote into a cacheable buffer
	during its interval. Device locked.
*/
void
v3d_clean_dirty_range(v3d_bo* buffer)
{
	if (!buffer->cpuDirty)
		return;
	if (buffer->dirtyEnd > buffer->dirtyStart) {
		v3d_sync_cache_range(buffer, buffer->dirtyStart, buffer->dirtyEnd,
			false);
	}
	buffer->cpuDirty = false;
	buffer->dirtyStart = buffer->dirtyEnd = 0;
}


void
v3d_mark_dirty(v3d_bo* buffer, size_t from, size_t to)
{
	if (!buffer->cpuDirty || buffer->dirtyEnd <= buffer->dirtyStart) {
		buffer->dirtyStart = from;
		buffer->dirtyEnd = to;
	} else {
		buffer->dirtyStart = std::min(buffer->dirtyStart, from);
		buffer->dirtyEnd = std::max(buffer->dirtyEnd, to);
	}
	buffer->cpuDirty = true;
}


/*!	The GPU reads and writes RAM behind the CPU caches' back: what the
	allocation left in the caches goes out, and the area (and its clones,
	which inherit the type) is not cached from then on.
*/
status_t
v3d_make_uncached(area_id area, void* address, size_t size)
{
	v3d_sync_cache_lines((addr_t)address, (addr_t)address + size, false);
	memory_full_barrier();
	return vm_set_area_memory_type(area, 0, B_WRITE_COMBINING_MEMORY);
}


// #pragma mark - GPU address space


/*!	Writes the page table entries of \a buffer, run by run of the physical
	memory at its address. Device locked.
*/
static status_t
map_buffer_pages(v3d_info* info, v3d_bo* buffer)
{
	uint32 page = buffer->page;
	size_t offset = 0;
	while (offset < buffer->size) {
		physical_entry entry;
		status_t status = get_memory_map(buffer->address + offset,
			buffer->size - offset, &entry, 1);
		if (status != B_OK && status != B_BUFFER_OVERFLOW)
			entry.size = 0;
		entry.size = std::min((size_t)entry.size, buffer->size - offset);
		uint32 next = entry.size != 0 ? v3d_map_run(info->pageTable, page,
			entry.address, entry.size, info->physicalWidth) : 0;
		if (next == 0) {
			v3d_unmap_pages(info->pageTable, buffer->page,
				page - buffer->page);
			return B_ERROR;
		}
		page = next;
		offset += entry.size;
	}
	memory_full_barrier();
	return B_OK;
}


// #pragma mark - limits


/*!	What \a team is charged for its buffers' memory; created (at 0) if
	\a create. Device locked.
*/
static v3d_team_usage*
team_usage(v3d_info* info, team_id team, bool create)
{
	for (v3d_team_usage* usage = info->teams; usage != NULL;
			usage = usage->next) {
		if (usage->team == team)
			return usage;
	}
	if (!create)
		return NULL;

	v3d_team_usage* usage = (v3d_team_usage*)calloc(1, sizeof(*usage));
	if (usage == NULL)
		return NULL;
	usage->team = team;
	usage->next = info->teams;
	info->teams = usage;
	return usage;
}


/*!	Takes \a size bytes for \a team (none if negative) out of the limits,
	or refuses. Device locked.
*/
static status_t
charge(v3d_info* info, team_id team, size_t size)
{
	if (!v3d_fits_limit(info->lockedBytes, size, info->maxLockedBytes))
		return B_NO_MEMORY;
	if (team >= 0) {
		v3d_team_usage* usage = team_usage(info, team, false);
		if (!v3d_fits_limit(usage != NULL ? usage->bytes : 0, size,
				info->maxTeamBytes)) {
			return B_NO_MEMORY;
		}
		if (usage == NULL && (usage = team_usage(info, team, true)) == NULL)
			return B_NO_MEMORY;
		usage->bytes += size;
	}
	info->lockedBytes += size;
	return B_OK;
}


static void
uncharge(v3d_info* info, team_id team, size_t size)
{
	info->lockedBytes -= size;
	v3d_team_usage* usage = team >= 0 ? team_usage(info, team, false) : NULL;
	if (usage == NULL)
		return;
	usage->bytes -= size;
	if (usage->bytes != 0)
		return;

	for (v3d_team_usage** link = &info->teams; *link != NULL;
			link = &(*link)->next) {
		if (*link == usage) {
			*link = usage->next;
			break;
		}
	}
	free(usage);
}


/*!	Frees the pages of a buffer the GPU can no longer reach, and the
	buffer. Device locked.
*/
static void
free_pages(v3d_info* info, v3d_bo* buffer)
{
	delete_area(buffer->area);
	uncharge(info, buffer->owner, buffer->size);
	free(buffer);
}


/*!	Keeps the pages of a buffer the GPU may still reach (they are lost
	until the next boot), and frees the buffer. Device locked.
*/
static void
keep_pages(v3d_info* info, v3d_bo* buffer)
{
	V3D_TRACE("keeping %" B_PRIuSIZE " bytes the GPU may still reach\n",
		buffer->size);
	free(buffer);
}


/*!	Gives the GPU range of \a buffer free again. Device locked. */
static void
unlink_buffer(v3d_info* info, v3d_bo* buffer)
{
	for (v3d_bo** link = &info->buffers; *link != NULL;
			link = &(*link)->next) {
		if (*link == buffer) {
			*link = buffer->next;
			return;
		}
	}
}


/*!	Takes the pages of \a buffer out of the GPU's address space and frees
	them unless the GPU may still reach them (spec 2.5). When the MMU flush
	fails, the buffer, and its GPU range, wait in the quarantine until the
	executor has reset the core (only the executor resets: it owns the
	registers while a job runs); the pages of a wedged core are kept. An
	unpowered core reaches nothing. Device locked.
*/
static void
release(v3d_info* info, v3d_bo* buffer)
{
	v3d_unmap_pages(info->pageTable, buffer->page, buffer->pageCount);
	memory_full_barrier();
	if (v3d_mmu_flush(info) != B_OK && info->powered) {
		// the MMU may still translate its range: not given out again yet
		buffer->chain = info->quarantine;
		info->quarantine = buffer;
		if (!info->needsReset) {
			info->needsReset = true;
			release_sem_etc(info->jobSemaphore, 1, B_DO_NOT_RESCHEDULE);
		}
		return;
	}
	unlink_buffer(info, buffer);
	if (info->wedged)
		keep_pages(info, buffer);
	else
		free_pages(info, buffer);
}


/*!	After the executor's reset: frees the buffers whose MMU flush failed,
	unless the core is wedged now. Device locked.
*/
void
v3d_free_quarantine(v3d_info* info)
{
	while (info->quarantine != NULL) {
		v3d_bo* buffer = info->quarantine;
		info->quarantine = buffer->chain;
		unlink_buffer(info, buffer);
		if (info->wedged)
			keep_pages(info, buffer);
		else
			free_pages(info, buffer);
	}
}


/*!	Creates a buffer with its range of the GPU's address space and its page
	table entries, belonging to \a owner (a team, or none if negative).
	Device locked. The buffer starts with one reference.
*/
status_t
v3d_create_buffer(v3d_info* info, size_t size, team_id owner,
	v3d_bo*& _buffer, bool cacheable)
{
	size = ROUNDUP(size, B_PAGE_SIZE);
	if (size == 0 || size > kMaxBufferSize)
		return B_BAD_VALUE;
	if (!info->powered)
		return B_DEVICE_NOT_FOUND;

	v3d_bo* buffer = (v3d_bo*)calloc(1, sizeof(v3d_bo));
	if (buffer == NULL)
		return B_NO_MEMORY;

	buffer->size = size;
	buffer->pageCount = size >> kV3dPageShift;
	buffer->references = 1;
	buffer->owner = owner;
	buffer->cacheable = cacheable;
	buffer->cpuOwned = cacheable;
	if (cacheable)
		v3d_mark_dirty(buffer, 0, size);

	v3d_bo** link;
	buffer->page = v3d_find_free_pages(&info->buffers, buffer->pageCount,
		link);
	status_t status = buffer->page != 0 ? charge(info, owner, size)
		: B_NO_MEMORY;
	if (status != B_OK) {
		free(buffer);
		return status;
	}

	virtual_address_restrictions virtualRestrictions = {};
	physical_address_restrictions physicalRestrictions = {};
	buffer->area = create_area_etc(B_SYSTEM_TEAM, "v3d buffer", size,
		B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0,
		&virtualRestrictions, &physicalRestrictions,
		(void**)&buffer->address);
	if (buffer->area < 0) {
		status = buffer->area;
		uncharge(info, owner, size);
		free(buffer);
		return status;
	}
	// the range is taken from here on; release() gives it back
	buffer->next = *link;
	*link = buffer;

	status = map_buffer_pages(info, buffer);
	if (status == B_OK && !cacheable)
		status = v3d_make_uncached(buffer->area, buffer->address, size);
	if (status != B_OK) {
		release(info, buffer);
		return status;
	}

	if (v3d_mmu_flush(info) != B_OK && info->powered)
		V3D_TRACE("MMU flush failed after mapping a buffer\n");
		// harmless: the range was free, and a range is given out again
		// only after its last flush succeeded (see release()), so the
		// MMU can hold nothing but invalid entries for it

	_buffer = buffer;
	return B_OK;
}


/*!	Drops a reference; the last one releases the buffer. Device locked. */
void
v3d_put_buffer(v3d_info* info, v3d_bo* buffer)
{
	if (--buffer->references > 0)
		return;

	release(info, buffer);
}


// #pragma mark - handles


v3d_bo*
v3d_lookup_buffer(v3d_file* file, uint32 handle)
{
	if (handle == 0 || handle > file->bufferCount)
		return NULL;
	return file->buffers[handle - 1];
}


/*!	A free handle for \a buffer, growing the table as needed. Device
	locked.
*/
status_t
v3d_add_handle(v3d_file* file, v3d_bo* buffer, uint32& _handle)
{
	uint32 index = 0;
	while (index < file->bufferCount && file->buffers[index] != NULL)
		index++;
	if (index == file->bufferCount) {
		uint32 count = std::max(file->bufferCount * 2, (uint32)64);
		v3d_bo** table = (v3d_bo**)realloc(file->buffers,
			count * sizeof(v3d_bo*));
		if (table == NULL)
			return B_NO_MEMORY;
		memset(table + file->bufferCount, 0,
			(count - file->bufferCount) * sizeof(v3d_bo*));
		file->buffers = table;
		file->bufferCount = count;
	}

	file->buffers[index] = buffer;
	_handle = index + 1;
	return B_OK;
}
