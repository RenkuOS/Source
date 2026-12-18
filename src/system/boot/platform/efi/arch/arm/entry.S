/*
 * Copyright 2011, François Revol <revol@free.fr>.
 * All rights reserved. Distributed under the terms of the MIT License.
 */

#include <asm_defs.h>


	.arch_extension virt
	.text

/*	status_t arch_enter_kernel(uint32_t ttbr, struct kernel_args *kernelArgs,
		addr_t kernelEntry, addr_t kernelStackTop);

	r0	- ttbr
	r1	- kernelArgs
	r2	- kernelEntry
	r3	- kernelStackTop
*/
FUNCTION(arch_enter_kernel):

	// check whether we are running in HYP mode
	mrs		r9, cpsr
	and		r9, r9, #0x1f

	// proceed to _pl1_entry if we're not in HYP mode
	cmp		r9, #0x1a
	bne		_pl1_entry

	// set SVC mode in SPSR
	mrs		r9, cpsr
	bic		r9, r9, #0x1f
	orr		r9, r9, #0x13
	msr		spsr_cxsf, r9

	// load PL1 entry point address
	adr		lr, _pl1_entry
	msr		elr_hyp, lr

	// drop to PL1 SVC mode
	eret

_pl1_entry:

	mov		r5,r0
	mov		r4,r2

	// set up kernel _start args
	mov		r0,r1	// kernelArgs
	mov		r1,#0	// currentCPU=0

	// enable full access for coprocessors P10, P11
	// by setting the required flags in Access Control Register
	MRC p15, #0, r9, c1, c0, #2
	orr r9, r9, #0x00f00000
	MCR p15, #0, r9, c1, c0, #2

	// flush prefetch buffer
	mov r9, #0
	MCR p15, #0, r9, c7, c5, #4

	// enable FPU
	mov r9, #0x40000000
	FMXR FPEXC, r9

	// flush TLB
	MCR p15, 0, r1, c8, c7, 0

	// On a Cortex-A9 MPCore the table walks and the cache and TLB maintenance
	// operations are only coherent once the CPU takes part in SMP
	// (ACTLR.SMP and ACTLR.FW). The bits may be read-only, so only write them
	// when they are not set yet.
	mrc		p15, 0, r9, c0, c0, 0	// MIDR
	movw	r10, #0xfff0			// no literal pool: this code is copied
	movt	r10, #0xff0f			// to a trampoline page
	and		r9, r9, r10
	movw	r10, #0xc090
	movt	r10, #0x410f			// ARM Cortex-A9
	cmp		r9, r10
	bne		1f
	mrc		p15, 0, r9, c0, c0, 5	// MPIDR
	tst		r9, #0x40000000			// U bit: uniprocessor
	bne		1f
	mrc		p15, 0, r9, c1, c0, 1	// ACTLR
	tst		r9, #0x40				// SMP
	orreq	r9, r9, #0x41			// SMP | FW
	mcreq	p15, 0, r9, c1, c0, 1
	isb
1:

	// set TTBR0
	// cacheability attributes for the page tables are:
	// Normal Memory, Inner/Outer Write-Back no Write-Allocate Cacheable

	// Note that this relies on ARMv7 multiprocessing extensions
	// on uniprocessors we need only the flag 0x01 i.e. Inner Cacheable

	// and Shareable (0x02): the walks of all CPUs see the same tables
	orr		r5, r5, #0x5b
	mcr		p15, 0, r5, c2, c0, 0

	// initialize TTBCR to zero (no LPAE, use only TTBR0)
	MCR p15, 0, r1, c2, c0, 2

	// flush TLB (again)
	MCR p15, 0, r1, c8, c7, 0

	// write DACR
	mov		r9, #0x00000001
	mcr		p15, 0, r9, c3, c0, 0

	// configure PRRR and NMRR for TEX remap

	// set PRRR as follows:
	// - memory type 0 is Strongly Ordered
	// - memory type 1 is Shareable Device
	// - all others are normal memory
	// - all Normal and Device memory is Shareable, whatever the S bit of its
	//   descriptor (NS0/NS1, DS0/DS1), so that the caches of all CPUs of
	//   a multiprocessor are coherent for it
	// - all Shareable Normal memory regions are Outer Shareable
	mov		r9, #0x0000aaa4
	orr		r9, #0x000f0000
	mcr		p15, 0, r9, c10, c2, 0

	// set NMRR as follows:
	// - memory type 2 is Inner/Outer Write-Through
	// - memory type 3 (all normal memory) is Inner/Outer Write-Back,
	//   Write-Allocate, as Linux uses it on Cortex-A9: without, every store
	//   that misses the cache goes to memory
	// - don't care about the rest
	mov		r9, #0x00000060
	orr		r9, #0x00600000
	mcr		p15, 0, r9, c10, c2, 1

	// ensure the PRRR and NMRR registers are updated before enabling MMU
	dsb
	isb

	// enable MMU and caches
	mrc		p15, 0, r9, c1, c0, 0
	orr		r9, r9, #0x20000000		// access flag enabled
	orr		r9, r9, #0x10000000		// TEX remap enabled
	orr		r9, r9, #0x00001000		// i-cache enabled
	orr		r9, r9, #0x00000004		// d-cache enabled
	orr		r9, r9, #0x00000001		// MMU enabled
	mcr		p15, 0, r9, c1, c0, 0

	// set the kernel stack
	mov		sp,r3

	// call the kernel
	mov		pc,r4

	// return
	mov		r0,#-1	// B_ERROR
	mov		pc,lr

FUNCTION_END(arch_enter_kernel)

