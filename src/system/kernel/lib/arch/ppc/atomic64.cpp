/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include <KernelExport.h>
#include <util/AutoLock.h>


// PPC32 has no doubleword reservation instruction. Serialize the compiler's
// 64-bit atomic helpers, including accesses from interrupt handlers.
static spinlock sAtomicLock = B_SPINLOCK_INITIALIZER;


extern "C" uint64
__atomic_fetch_add_8(volatile void* address, uint64 value, int)
{
	InterruptsSpinLocker locker(sAtomicLock);
	volatile uint64* target = static_cast<volatile uint64*>(address);
	uint64 previous = *target;
	*target = previous + value;
	return previous;
}


extern "C" void
__atomic_store_8(volatile void* address, uint64 value, int)
{
	InterruptsSpinLocker locker(sAtomicLock);
	*static_cast<volatile uint64*>(address) = value;
}


extern "C" uint64
__atomic_load_8(const volatile void* address, int)
{
	InterruptsSpinLocker locker(sAtomicLock);
	return *static_cast<const volatile uint64*>(address);
}
