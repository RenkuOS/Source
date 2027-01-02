/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Ported-from: RenkuOS/Source pull request 2179, commit c08f9aeb2867,
//	src/add-ons/kernel/drivers/gpu/bcm2711_v3d/buffers.cpp
//	Changed: the page tables, the address space per file, and heaps that grow
// Ported-from-license: MIT


/*!	Buffers and address spaces.

	A buffer is locked RAM with a range of its file's address space. The CPU
	does not cache it, unless the program asked for that. The GPU translates
	addresses with a page directory and page tables, which are in uncached
	memory as well.

	The GPU keeps translations and may still have writes under way, so memory
	is only freed while no job of its file runs: after each job the GPU is
	reset and its MMUs leave the file's address space (end_job()).

	The layout follows the bcm2711_v3d driver. All functions but
	create_gpu_page(), delete_gpu_page() and sync_buffer() need the device lock.
*/


#include "mali_private.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <vm/vm.h>


static const uint32 kFirstAddress = B_PAGE_SIZE;
	// 0 is no buffer
static const uint32 kFirstHeapChunk = 32 * 1024;


/*!	Writes back what the CPU's caches hold of the memory, and drops it. */
static void
flush_cpu_caches(void* address, size_t size)
{
	uint64 cacheType;
	asm volatile("mrs %0, ctr_el0" : "=r"(cacheType));
	size_t lineSize = (size_t)4 << ((cacheType >> 16) & 0xf);
	for (addr_t line = (addr_t)address; line < (addr_t)address + size;
			line += lineSize) {
		asm volatile("dc civac, %0" : : "r"(line) : "memory");
	}
	memory_full_barrier();
}


static area_id
create_gpu_area(size_t size, void*& _address, bool cached = false)
{
	virtual_address_restrictions virtualRestrictions = {};
	physical_address_restrictions physicalRestrictions = {};
	area_id area = create_area_etc(B_SYSTEM_TEAM, "mali memory", size,
		B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0,
		&virtualRestrictions, &physicalRestrictions, &_address);
	if (area < 0)
		return area;
	// The memory was cleared through the caches.
	flush_cpu_caches(_address, size);
	status_t status = cached ? B_OK
		: vm_set_area_memory_type(area, 0, B_WRITE_COMBINING_MEMORY);
	if (status != B_OK) {
		delete_area(area);
		return status;
	}
	return area;
}


/*!	A run of physical memory at \a address, at most \a size bytes; the MMU
	knows 32 bit addresses only.
*/
static status_t
get_run(void* address, size_t size, physical_entry& _run)
{
	status_t status = get_memory_map(address, size, &_run, 1);
	if (status != B_OK && status != B_BUFFER_OVERFLOW)
		return status;
	_run.size = std::min((size_t)_run.size, size);
	if (_run.size == 0 || _run.address + _run.size > (uint64)1 << 32)
		return B_BAD_ADDRESS;
	return B_OK;
}


/*!	One zeroed page for the GPU itself, such as a page table. */
uint32*
create_gpu_page(phys_addr_t& _physical)
{
	void* address;
	area_id area = create_gpu_area(B_PAGE_SIZE, address);
	if (area < 0)
		return NULL;
	physical_entry run;
	if (get_run(address, B_PAGE_SIZE, run) != B_OK) {
		delete_area(area);
		return NULL;
	}
	_physical = run.address;
	return (uint32*)address;
}


void
delete_gpu_page(uint32* page)
{
	if (page != NULL)
		delete_area(area_for(page));
}


//	#pragma mark - address space


static status_t
map_page(mali_file* file, uint32 address, phys_addr_t physical, uint32 flags)
{
	uint32 index = address >> 22;
	if (file->tables[index] == NULL) {
		phys_addr_t tableAddress;
		file->tables[index] = create_gpu_page(tableAddress);
		if (file->tables[index] == NULL)
			return B_NO_MEMORY;
		memory_full_barrier();
		file->directory[index] = (uint32)tableAddress | MMU_PRESENT;
	}
	file->tables[index][address / B_PAGE_SIZE % kPageEntries]
		= (uint32)physical | flags;
	return B_OK;
}


static void
unmap_pages(mali_file* file, uint32 address, size_t size)
{
	for (size_t offset = 0; offset < size; offset += B_PAGE_SIZE) {
		uint32 page = address + offset;
		if (file->tables[page >> 22] != NULL)
			file->tables[page >> 22][page / B_PAGE_SIZE % kPageEntries] = 0;
	}
	memory_full_barrier();
}


status_t
create_address_space(mali_file* file)
{
	file->directory = create_gpu_page(file->directoryAddress);
	if (file->directory == NULL)
		return B_NO_MEMORY;
	return map_page(file, BALANCER_WINDOW, file->info->balancerPageAddress,
		MMU_UNCACHED_PAGE);
}


void
delete_address_space(mali_file* file)
{
	if (file->info->unsafe)
		return;
	delete_gpu_page(file->directory);
	for (uint32 i = 0; i < kPageEntries; i++)
		delete_gpu_page(file->tables[i]);
}


//	#pragma mark - buffers


/*!	Gives \a buffer \a size more bytes of memory. */
static status_t
add_memory(mali_file* file, mali_buffer* buffer, uint32 size)
{
	mali_info* info = file->info;
	if (buffer->chunkCount == kMaxChunks
		|| size > info->maxBytes - info->usedBytes) {
		return B_NO_MEMORY;
	}

	void* memory;
	area_id area = create_gpu_area(size, memory, buffer->cached);
	if (area < 0)
		return area;

	uint32 address = buffer->address + buffer->backed;
	status_t status = B_OK;
	for (uint32 offset = 0; status == B_OK && offset < size;) {
		physical_entry run;
		status = get_run((uint8*)memory + offset, size - offset, run);
		for (uint32 i = 0; status == B_OK && i < run.size; i += B_PAGE_SIZE) {
			status = map_page(file, address + offset, run.address + i,
				MMU_CACHED_PAGE);
			offset += B_PAGE_SIZE;
		}
	}
	if (status != B_OK) {
		// no job has used these pages, so the GPU does not know them
		unmap_pages(file, address, size);
		delete_area(area);
		return status;
	}
	memory_full_barrier();

	buffer->chunks[buffer->chunkCount++] = area;
	buffer->backed += size;
	info->usedBytes += size;
	return B_OK;
}


/*!	Frees a buffer that the GPU no longer uses. */
static void
delete_buffer(mali_file* file, mali_buffer* buffer)
{
	unmap_pages(file, buffer->address, buffer->backed);
	mali_buffer** link = &file->buffers;
	while (*link != buffer)
		link = &(*link)->next;
	*link = buffer->next;

	if (!file->info->unsafe) {
		for (uint32 i = 0; i < buffer->chunkCount; i++)
			delete_area(buffer->chunks[i]);
		file->info->usedBytes -= buffer->backed;
	}
	free(buffer);
}


/*!	Creates a buffer with one reference, at the first gap in the address
	space that is large enough.
*/
status_t
create_buffer(mali_file* file, uint32 size, uint32 flags, mali_buffer*& _buffer)
{
	if (size == 0 || size > BALANCER_WINDOW)
		return B_BAD_VALUE;
	size = ROUNDUP(size, B_PAGE_SIZE);

	uint32 address = kFirstAddress;
	mali_buffer** link = &file->buffers;
	while (*link != NULL && (*link)->address - address < size) {
		address = (*link)->address + (*link)->size;
		link = &(*link)->next;
	}
	if (size > BALANCER_WINDOW - address)
		return B_NO_MEMORY;

	mali_buffer* buffer = (mali_buffer*)calloc(1, sizeof(mali_buffer));
	if (buffer == NULL)
		return B_NO_MEMORY;
	buffer->address = address;
	buffer->size = size;
	buffer->heap = (flags & LIMA_BO_FLAG_HEAP) != 0;
	buffer->cached = (flags & LIMA_HAIKU_BO_CACHED) != 0;
	buffer->references = 1;
	buffer->next = *link;
	*link = buffer;

	status_t status = add_memory(file, buffer,
		buffer->heap ? std::min(size, kFirstHeapChunk) : size);
	if (status != B_OK) {
		delete_buffer(file, buffer);
		return status;
	}
	_buffer = buffer;
	return B_OK;
}


/*!	Makes the CPU and the GPU see the same in \a buffer. The caller holds a
	reference, so this needs no lock. Going by the addresses of the kernel's
	area reaches what was cached through the program's area too.
*/
void
sync_buffer(mali_buffer* buffer)
{
	if (!buffer->cached)
		return;
	area_info info;
	if (get_area_info(buffer->chunks[0], &info) == B_OK)
		flush_cpu_caches(info.address, buffer->size);
}


/*!	Drops a reference. The last one frees the buffer, or leaves that to the
	job thread if a job of the file runs: it may use the buffer's addresses
	without saying so.
*/
void
put_buffer(mali_file* file, mali_buffer* buffer)
{
	if (--buffer->references > 0)
		return;
	mali_job* job = file->info->runningJob;
	if (job != NULL && job->file == file) {
		buffer->nextUnused = file->unused;
		file->unused = buffer;
	} else
		delete_buffer(file, buffer);
}


void
free_unused_buffers(mali_file* file)
{
	while (file->unused != NULL) {
		mali_buffer* buffer = file->unused;
		file->unused = buffer->nextUnused;
		delete_buffer(file, buffer);
	}
}


/*!	Doubles the memory of \a heap, within its size. */
status_t
grow_heap(mali_file* file, mali_buffer* heap)
{
	if (heap->backed == heap->size)
		return B_NO_MEMORY;
	return add_memory(file, heap,
		std::min(heap->backed, heap->size - heap->backed));
}
