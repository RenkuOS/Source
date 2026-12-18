/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Native Haiku kernel OS primitives for b43ac's Linux compatibility runtime.
 */

#include "haiku_os_shim.h"

#include <KernelExport.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>


void *
haiku_malloc(size_t size)
{
	return malloc(size ? size : 1);
}


void *
haiku_calloc(size_t n, size_t size)
{
	return calloc(n ? n : 1, size ? size : 1);
}


void *
haiku_realloc(void *ptr, size_t size)
{
	return realloc(ptr, size ? size : 1);
}


void
haiku_free(void *ptr)
{
	free(ptr);
}


void
haiku_vdprintf(const char *fmt, va_list ap)
{
	char buf[512];
	vsnprintf(buf, sizeof(buf), fmt, ap);
	dprintf("%s", buf);
}


void
haiku_dprintf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	haiku_vdprintf(fmt, ap);
	va_end(ap);
}


void
haiku_panic(const char *msg)
{
	panic("%s", msg);
}


int64_t
haiku_system_time_us(void)
{
	return (int64_t)system_time();
}


void
haiku_spin_us(unsigned long us)
{
	spin((bigtime_t)us);
}


void
haiku_snooze_us(int64_t us)
{
	snooze((bigtime_t)us);
}


unsigned long
haiku_disable_interrupts(void)
{
	return (unsigned long)disable_interrupts();
}


void
haiku_restore_interrupts(unsigned long state)
{
	restore_interrupts((cpu_status)state);
}


int32_t
haiku_create_sem(int32_t count, const char *name)
{
	return (int32_t)create_sem(count, name);
}


int32_t
haiku_delete_sem(int32_t sem)
{
	return (int32_t)delete_sem((sem_id)sem);
}


int32_t
haiku_acquire_sem(int32_t sem)
{
	status_t st;
	do {
		st = acquire_sem((sem_id)sem);
	} while (st == B_INTERRUPTED);
	return (int32_t)st;
}


int32_t
haiku_acquire_sem_timeout(int32_t sem, int64_t timeout_us)
{
	status_t st;
	do {
		st = acquire_sem_etc((sem_id)sem, 1, B_RELATIVE_TIMEOUT,
			(bigtime_t)timeout_us);
	} while (st == B_INTERRUPTED);
	return (int32_t)st;
}


int32_t
haiku_acquire_sem_nowait(int32_t sem)
{
	return (int32_t)acquire_sem_etc((sem_id)sem, 1, B_RELATIVE_TIMEOUT, 0);
}


int32_t
haiku_release_sem(int32_t sem)
{
	return (int32_t)release_sem((sem_id)sem);
}


int32_t
haiku_release_sem_noresched(int32_t sem)
{
	return (int32_t)release_sem_etc((sem_id)sem, 1, B_DO_NOT_RESCHEDULE);
}


int32_t
haiku_spawn_thread(int32_t (*fn)(void *), const char *name, void *arg)
{
	thread_id tid = spawn_kernel_thread((thread_func)fn, name,
		B_NORMAL_PRIORITY, arg);
	if (tid >= 0)
		resume_thread(tid);
	return (int32_t)tid;
}


void
haiku_wait_thread(int32_t tid)
{
	status_t ret;
	if (tid >= 0)
		wait_for_thread((thread_id)tid, &ret);
}


int32_t
haiku_create_dma_area(const char *name, size_t size, bool force_32bit,
	void **out_virt, uint64_t *out_phys)
{
	size_t aligned_size = (size + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1);
	if (aligned_size == 0)
		aligned_size = B_PAGE_SIZE;

	void *virt = NULL;
	uint32 lock_mode = force_32bit ? B_32_BIT_CONTIGUOUS : B_CONTIGUOUS;
	area_id area = create_area(name, &virt, B_ANY_KERNEL_ADDRESS,
		aligned_size, lock_mode, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return (int32_t)area;

	physical_entry entry;
	if (get_memory_map(virt, aligned_size, &entry, 1) != B_OK
		|| entry.size < aligned_size) {
		delete_area(area);
		return -1;
	}

	memset(virt, 0, aligned_size);
	*out_virt = virt;
	*out_phys = (uint64_t)entry.address;
	return (int32_t)area;
}


void
haiku_delete_dma_area(int32_t area)
{
	if (area >= 0)
		delete_area((area_id)area);
}


bool
haiku_virt_to_phys_contig(const void *addr, size_t size, uint64_t *out_phys)
{
	physical_entry entries[2];
	if (size == 0)
		return false;

	if (get_memory_map(addr, size, entries, 2) != B_OK)
		return false;

	if (entries[0].size < size)
		return false;

	*out_phys = (uint64_t)entries[0].address;
	return true;
}
