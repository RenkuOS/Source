/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


/*!	The PL310 (L2C-310) outer cache of Cortex-A9 systems, e.g. 1 MB on the
	NVIDIA Tegra 2. Firmwares may leave it off. It is only switched on when
	the kernel settings say "arm_l2_cache true": on the Toshiba AC100 the
	system hung after doing so (not understood yet).

	The CP15 cache maintenance operations stop at the outer cache: memory
	shared with a DMA engine must also be handled here, by physical address.
	Table walks are outer cacheable (TTBR), so page table updates only need
	to reach it.
*/


#include <KernelExport.h>

#include <arch/cpu.h>
#include <boot/kernel_args.h>
#include <driver_settings.h>
#include <smp.h>
#include <util/AutoLock.h>
#include <vm/vm.h>


#define L2X0_CTRL				0x100
#define L2X0_CTRL_ENABLE		(1U << 0)
#define L2X0_AUX_CTRL			0x104
#define L2X0_AUX_ASSOCIATIVITY	(1U << 16)	// 16 ways instead of 8
#define L2X0_AUX_SHARED_OVERRIDE	(1U << 22)
#define L2X0_AUX_INSTRUCTION_PREFETCH	(1U << 29)
#define L2X0_AUX_DATA_PREFETCH	(1U << 28)
#define L2X0_TAG_LATENCY		0x108
#define L2X0_DATA_LATENCY		0x10c
#define L2X0_CACHE_SYNC			0x730
#define L2X0_INV_WAY			0x77c
#define L2X0_CLEAN_LINE_PA		0x7b0
#define L2X0_INV_LINE_PA		0x770
#define L2X0_CLEAN_WAY			0x7bc
#define L2X0_LINE_SIZE			32


static volatile uint8* sL2;		// only set while the cache is on
static spinlock sL2Lock = B_SPINLOCK_INITIALIZER;


static inline uint32
read_reg(volatile uint8* base, uint32 offset)
{
	return *(volatile uint32*)(base + offset);
}


static inline void
write_reg(volatile uint8* base, uint32 offset, uint32 value)
{
	*(volatile uint32*)(base + offset) = value;
}


status_t
arm_l2_cache_init(kernel_args* args)
{
	if (args->arch_args.l2Cache.start == 0)
		return B_OK;

	void* settings = load_driver_settings("kernel");
	bool enable = get_driver_boolean_parameter(settings, "arm_l2_cache", false,
		true);
	bool prefetch = get_driver_boolean_parameter(settings, "arm_l2_prefetch",
		false, true);
	unload_driver_settings(settings);

	void* address;
	area_id area = map_physical_memory("pl310 l2 cache",
		args->arch_args.l2Cache.start, B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	if (area < B_OK)
		return area;
	volatile uint8* l2 = (volatile uint8*)address;

	if ((read_reg(l2, L2X0_CTRL) & L2X0_CTRL_ENABLE) != 0) {
		dprintf("L2 cache: on already\n");
		sL2 = l2;
		return B_OK;
	}
	if (!enable) {
		dprintf("L2 cache: left off (\"arm_l2_cache true\" switches it on)\n");
		delete_area(area);
		return B_OK;
	}

	// the latencies and the auxiliary control may only be set while it is off;
	// all memory is shareable (for SMP), which older revisions would not cache
	// without the override. The instruction and data prefetches stay off
	// unless "arm_l2_prefetch true" asks for them: on the AC100 (Tegra 2,
	// r2p0) they gained nothing in copies, reads or gzip and made strided
	// reads 8% slower.
	uint32 aux = read_reg(l2, L2X0_AUX_CTRL) | L2X0_AUX_SHARED_OVERRIDE;
	if (prefetch)
		aux |= L2X0_AUX_INSTRUCTION_PREFETCH | L2X0_AUX_DATA_PREFETCH;
	else
		aux &= ~(L2X0_AUX_INSTRUCTION_PREFETCH | L2X0_AUX_DATA_PREFETCH);
	write_reg(l2, L2X0_AUX_CTRL, aux);
	if (args->arch_args.l2TagLatency != 0)
		write_reg(l2, L2X0_TAG_LATENCY, args->arch_args.l2TagLatency);
	if (args->arch_args.l2DataLatency != 0)
		write_reg(l2, L2X0_DATA_LATENCY, args->arch_args.l2DataLatency);

	// it was off, so memory is up to date: just invalidate it
	uint32 ways = (read_reg(l2, L2X0_AUX_CTRL) & L2X0_AUX_ASSOCIATIVITY) != 0
		? 16 : 8;
	uint32 wayMask = (1U << ways) - 1;
	write_reg(l2, L2X0_INV_WAY, wayMask);
	for (int32 i = 0; i < 1000000
			&& (read_reg(l2, L2X0_INV_WAY) & wayMask) != 0; i++) {
	}
	write_reg(l2, L2X0_CACHE_SYNC, 0);

	write_reg(l2, L2X0_CTRL, L2X0_CTRL_ENABLE);
	asm volatile("dsb" : : : "memory");
	sL2 = l2;

	dprintf("L2 cache: on (cache id %#" B_PRIx32 "), %" B_PRIu32 " ways, aux %#"
		B_PRIx32 ", latencies "
		"%#" B_PRIx32 "/%#" B_PRIx32 "\n", read_reg(l2, 0), ways,
		read_reg(l2, L2X0_AUX_CTRL),
		read_reg(l2, L2X0_TAG_LATENCY), read_reg(l2, L2X0_DATA_LATENCY));
	return B_OK;
}


/*!	Writes the lines of the range to the given register, one by one, then
	waits for them. Clean and invalidate are done as two operations: the
	combined one is broken on early PL310 revisions (erratum 588369).
*/
static void
outer_cache_range(phys_addr_t address, size_t size, bool clean,
	bool invalidate)
{
	if (sL2 == NULL || size == 0)
		return;

	phys_addr_t end = address + size;
	address &= ~(phys_addr_t)(L2X0_LINE_SIZE - 1);

	// A few pages at a time: the lock keeps interrupts off, and a large range
	// (a 5 MB frame buffer is 160000 lines) would otherwise hold them off for
	// milliseconds.
	const phys_addr_t kChunk = 4 * B_PAGE_SIZE;
	asm volatile("dsb" : : : "memory");
	for (phys_addr_t chunk = address; chunk < end; chunk += kChunk) {
		phys_addr_t chunkEnd = chunk + kChunk < end ? chunk + kChunk : end;
		InterruptsSpinLocker locker(sL2Lock);
		for (phys_addr_t line = chunk; line < chunkEnd;
				line += L2X0_LINE_SIZE) {
			if (clean)
				write_reg(sL2, L2X0_CLEAN_LINE_PA, (uint32)line);
			if (invalidate)
				write_reg(sL2, L2X0_INV_LINE_PA, (uint32)line);
		}
		write_reg(sL2, L2X0_CACHE_SYNC, 0);
		asm volatile("dsb" : : : "memory");
	}
}


/*!	Drains the outer cache's store buffer before the CPU waits for an
	interrupt (PL310 erratum 769419, revisions up to r3p1).
*/
void
arm_outer_cache_idle_sync(void)
{
	if (sL2 == NULL)
		return;

	InterruptsSpinLocker locker(sL2Lock);
	asm volatile("dsb" : : : "memory");
	write_reg(sL2, L2X0_CACHE_SYNC, 0);
	asm volatile("dsb" : : : "memory");
}


void
arm_outer_cache_clean_range(phys_addr_t address, size_t size)
{
	outer_cache_range(address, size, true, false);
}


void
arm_outer_cache_flush_range(phys_addr_t address, size_t size)
{
	outer_cache_range(address, size, true, true);
}


/*!	Writes back everything the outer cache holds, without discarding it. For
	ranges that are not much smaller than the cache this is faster than going
	through them line by line: the controller finds the dirty lines on its own.
	No other maintenance operation may be started while it does (it would be
	answered with an error), hence the lock is held; one way at a time, so that
	interrupts are not held off for longer than that takes.
*/
void
arm_outer_cache_clean_all(void)
{
	if (sL2 == NULL)
		return;

	uint32 ways = (read_reg(sL2, L2X0_AUX_CTRL) & L2X0_AUX_ASSOCIATIVITY) != 0
		? 16 : 8;
	asm volatile("dsb" : : : "memory");
	for (uint32 way = 0; way < ways; way++) {
		InterruptsSpinLocker locker(sL2Lock);
		write_reg(sL2, L2X0_CLEAN_WAY, 1U << way);
		while ((read_reg(sL2, L2X0_CLEAN_WAY) & (1U << way)) != 0) {
		}
		write_reg(sL2, L2X0_CACHE_SYNC, 0);
		asm volatile("dsb" : : : "memory");
	}
}
