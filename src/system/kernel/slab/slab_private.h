/*
 * Copyright 2007, Hugo Santos. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Hugo Santos, hugosantos@gmail.com
 */
#ifndef SLAB_PRIVATE_H
#define SLAB_PRIVATE_H


#include <stddef.h>

#include <slab/Slab.h>
#include <vm/VMAddressSpace.h>


static const size_t kMinObjectAlignment = 8;


void		request_memory_manager_maintenance();

void*		block_alloc_early(size_t size);


/*!	Returns whether the current thread may have locked the kernel address
	space. It must not wait for a thread that creates a slab area then, as that
	needs to lock the kernel address space, too.
	A thread with a read lock has to pass CACHE_DONT_LOCK_KERNEL_SPACE. One with
	a write lock should, but we can tell anyway.
*/
static inline bool
kernel_space_may_be_locked(uint32 flags)
{
	if ((flags & CACHE_DONT_LOCK_KERNEL_SPACE) != 0)
		return true;

	VMAddressSpace* addressSpace = VMAddressSpace::Kernel();
	return addressSpace != NULL
		&& addressSpace->IsWriteLockedByCurrentThread();
}


static inline void*
slab_internal_alloc(size_t size, uint32 flags)
{
	if (flags & CACHE_DURING_BOOT)
		return block_alloc_early(size);

	return malloc_etc(size, flags);
}


static inline void
slab_internal_free(void* buffer, uint32 flags)
{
	free_etc(buffer, flags);
}


#endif	// SLAB_PRIVATE_H
