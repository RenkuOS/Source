/*
** Copyright 2003-2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
** Distributed under the terms of the MIT License.
*/
#ifndef _KERNEL_ARCH_ARM_CPU_H
#define _KERNEL_ARCH_ARM_CPU_H


#define CPU_MAX_CACHE_LEVEL 8
#define CACHE_LINE_SIZE 64
	// TODO: Could be 32-bits sometimes?


#define isb() __asm__ __volatile__("isb" : : : "memory")
#define dsb() __asm__ __volatile__("dsb" : : : "memory")
#define dmb() __asm__ __volatile__("dmb" : : : "memory")
#define wfi() __asm__ __volatile__("wfi" : : : "memory")

#define arch_cpu_enable_user_access()
#define arch_cpu_disable_user_access()


#ifndef _ASSEMBLER

#include <arch/arm/arch_thread_types.h>
#include <kernel.h>

/**! Values for arch_cpu_info.arch */
enum {
	ARCH_ARM_PRE_ARM7,
	ARCH_ARM_v3,
	ARCH_ARM_v4,
	ARCH_ARM_v4T,
	ARCH_ARM_v5,
	ARCH_ARM_v5T,
	ARCH_ARM_v5TE,
	ARCH_ARM_v5TEJ,
	ARCH_ARM_v6,
	ARCH_ARM_v7
};

typedef struct arch_cpu_info {
	/* For a detailed interpretation of these values,
	   see "The System Control coprocessor",
	   "Main ID register" in your ARM ARM */
	int implementor;
	int part_number;
	int revision;
	int variant;
	int arch;
} arch_cpu_info;

#ifdef __cplusplus
extern "C" {
#endif


#define DEFINE_ARM_GET_REG(name, cp, opc1, crn, crm, opc2) \
	static inline uint32 \
	arm_get_##name(void) \
	{ \
		uint32 res; \
		asm volatile ("mrc " #cp ", " #opc1 ", %0, " #crn ", " #crm ", " #opc2 : "=r" (res)); \
		return res; \
	}


#define DEFINE_ARM_SET_REG(name, cp, opc1, crn, crm, opc2) \
	static inline void \
	arm_set_##name(uint32 val) \
	{ \
		asm volatile ("mcr " #cp ", " #opc1 ", %0, " #crn ", " #crm ", " #opc2 :: "r" (val)); \
	}


/* CP15 c1, System Control Register */
DEFINE_ARM_GET_REG(sctlr, p15, 0, c1, c0, 0)
DEFINE_ARM_SET_REG(sctlr, p15, 0, c1, c0, 0)

/* CP15 c2, Translation table support registers */
DEFINE_ARM_GET_REG(ttbr0, p15, 0, c2, c0, 0)
DEFINE_ARM_SET_REG(ttbr0, p15, 0, c2, c0, 0)
DEFINE_ARM_GET_REG(ttbr1, p15, 0, c2, c0, 1)
DEFINE_ARM_SET_REG(ttbr1, p15, 0, c2, c0, 1)
DEFINE_ARM_GET_REG(ttbcr, p15, 0, c2, c0, 2)
DEFINE_ARM_SET_REG(ttbcr, p15, 0, c2, c0, 2)

/* CP15 c5 and c6, Memory system fault registers */
DEFINE_ARM_GET_REG(dfsr, p15, 0, c5, c0, 0)
DEFINE_ARM_GET_REG(ifsr, p15, 0, c5, c0, 1)
DEFINE_ARM_GET_REG(dfar, p15, 0, c6, c0, 0)
DEFINE_ARM_GET_REG(ifar, p15, 0, c6, c0, 2)

/* CP15 c13, Process, context and thread ID registers */
DEFINE_ARM_GET_REG(tpidruro, p15, 0, c13, c0, 3)
DEFINE_ARM_SET_REG(tpidruro, p15, 0, c13, c0, 3)
DEFINE_ARM_GET_REG(tpidrprw, p15, 0, c13, c0, 4)
DEFINE_ARM_SET_REG(tpidrprw, p15, 0, c13, c0, 4)


#undef DEFINE_ARM_GET_REG
#undef DEFINE_ARM_SET_REG


static inline uint32
arm_get_mvfr0(void)
{
	uint32 res;
	asm volatile ("vmrs %0, mvfr0" : "=r" (res));
	return res;
}


/* True if the VFP has 32 double registers (d0-d31), false for VFPv3-D16 */
extern bool gARMHasVFPD32;


static inline addr_t
arm_get_fp(void)
{
	uint32 res;
	asm volatile ("mov %0, fp": "=r" (res));
	return res;
}


/*!	Cleans the data cache lines covering the given range to the point of
	coherency. The translation table walker does not necessarily look into the
	L1 data cache (e.g. on Cortex-A9 without ACTLR.SMP), so page table updates
	must be pushed out before they are used.
*/
static inline void
arm_clean_dcache_range(const void* address, size_t size)
{
	uint32 ctr;
	asm volatile ("mrc p15, 0, %0, c0, c0, 1" : "=r" (ctr));
	addr_t lineSize = 4 << ((ctr >> 16) & 0xf);

	addr_t line = (addr_t)address & ~(lineSize - 1);
	addr_t end = (addr_t)address + size;
	dsb();
	for (; line < end; line += lineSize)
		asm volatile ("mcr p15, 0, %0, c7, c10, 1" : : "r" (line) : "memory");
	dsb();
}


void arch_cpu_invalidate_TLB_page(addr_t page);
void arm_sync_icache_page(phys_addr_t physicalAddress);
status_t arm_clean_dcache_range_pou(addr_t start, addr_t end,
	addr_t lineSize, void (**faultHandler)(void));
void arm_local_tlb_invalidate(void);
void arm_clean_invalidate_dcache_all(void);

// The outer (level 2) cache is not reached by the CP15 cache maintenance
// operations: memory shared with a DMA engine must also be cleaned or
// invalidated there, by physical address. No-ops without an outer cache.
void arm_outer_cache_clean_range(phys_addr_t address, size_t size);
void arm_outer_cache_flush_range(phys_addr_t address, size_t size);
	// clean and invalidate
void arm_outer_cache_clean_all(void);
void arm_outer_cache_idle_sync(void);

static inline void
arch_cpu_pause(void)
{
	// TODO: ARM Priority pause call
}


static inline void
arch_cpu_idle(void)
{
	// PL310 erratum 769419: the outer cache does not drain its store buffer
	// by itself, so a store could stay invisible to the other CPUs and to
	// devices for as long as this one sleeps
	arm_outer_cache_idle_sync();
	wfi();
}


/*!	Waits for an interrupt with interrupts disabled: returns once one is
	pending (it is handled when interrupts are enabled again). For suspend
	to idle (s2idle.cpp), which must not miss the wake-up between deciding
	to wait and waiting.
*/
static inline void
arch_cpu_wait_for_interrupt(void)
{
	// WFI also ends on a masked interrupt
	arch_cpu_idle();
}


#ifdef __cplusplus
};
#endif

#endif	// !_ASSEMBLER

#endif	/* _KERNEL_ARCH_ARM_CPU_H */
