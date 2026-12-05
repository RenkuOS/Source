/*
 * Copyright 2012-2022, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ithamar R. Adema <ithamar@upgrade-android.com>
 *
 */

#include <arch/arm/arch_cpu_defs.h>

#include <asm_defs.h>


.macro DISABLE_INTERRUPTS
	mrs		r0, cpsr
	orr		r0, r0, #(CPSR_I | CPSR_F)
	msr		cpsr_c, r0
.endm

/* Calls \handler with the iframe, around it saves and restores the VFP
   registers: the kernel uses them too (the compiler does for 64 bit
   copies), and an exception may interrupt code using them at any point.
   The saved registers are right below the iframe, aligned down to 8 bytes
   like the stack the handler is called with, see
   arm_exception_fpu_context(). */
#define EXCEPTION_FPU_AREA_SIZE	264		/* sizeof(arch_fpu_context) */
.macro CALL_HANDLER_SAVING_VFP handler
	mov		r4, sp						/* iframe */
	sub		sp, sp, #EXCEPTION_FPU_AREA_SIZE
	bic		sp, sp, #7					/* the AAPCS wants 8 byte alignment */
	mov		r0, sp
	bl		arm_save_fpu
	mov		r0, r4
	mov		fp, r0
	bl		\handler
	DISABLE_INTERRUPTS
	mov		r0, sp
	bl		arm_restore_fpu
	mov		sp, r4
.endm

/* The following two macros are taken from FreeBSD... */

.macro PUSH_FRAME_IN_SVC
	stmdb	sp, {r0-r3}					/* Save 4 registers */
	mov		r0, lr						/* Save xxx32 r14 */
	mov		r1, sp						/* Save xxx32 sp */
	mrs		r3, spsr					/* Save xxx32 spsr */
	mrs		r2, cpsr					/* Get the CPSR */
	bic		r2, r2, #(CPSR_MODE_MASK)	/* Fix for SVC mode */
	orr		r2, r2, #(CPSR_MODE_SVC)
	msr		cpsr_c, r2					/* Punch into SVC mode */
	mov		r2, sp						/* Save SVC sp */
	str		r0, [sp, #-4]!				/* Push return address */
	str		lr, [sp, #-4]!				/* Push SVC lr */
	str		r2, [sp, #-4]!				/* Push SVC sp */
	msr		spsr_fsxc, r3				/* Restore correct spsr */
	ldmdb	r1, {r0-r3}					/* Restore 4 regs from xxx mode */
	sub		sp, sp, #(4*15)				/* Adjust the stack pointer */
	stmia	sp, {r0-r12}				/* Push the user mode registers */
	add		r0, sp, #(4*13)				/* Adjust the stack pointer */
	stmia	r0, {r13-r14}^				/* Push the user mode registers */
	mov		r0, r0						/* NOP for previous instruction */
	mrs		r0, spsr
	str		r0, [sp, #-4]!				/* Save spsr */
.endm

.macro PULL_FRAME_FROM_SVC_AND_EXIT
	ldr		r0, [sp], #0x0004			/* Get the SPSR from stack */
	msr		spsr_fsxc, r0				/* restore SPSR */
	ldmia	sp, {r0-r14}^				/* Restore registers (usr mode) */
	mov		r0, r0						/* NOP for previous instruction */
	add		sp, sp, #(4*15)				/* Adjust the stack pointer */
	ldmia	sp, {sp, lr, pc}^			/* Restore lr and exit */
.endm

/* The following two macros are adapted from the two macros above, taken from FreeBSD. */

.macro	PUSH_FRAME
	str		lr, [sp, #-4]!				/* Push the return address */
	sub		sp, sp, #(4*17)				/* Adjust the stack pointer */
	stmia	sp, {r0-r12}				/* Store the general purpose registers */
	add		r0, sp, #(4*13)				/* Adjust the stack pointer */
	stmia	r0, {r13-r14}^				/* Store the user mode sp and lr registers */
	mrs		r0, spsr					/* Store the SPSR */
	str		r0, [sp, #-4]!
	mov		r0, #0						/* Fill in svc mode sp and lr with zeroes */
	str		r0, [sp, #(4*16)]
	str		r0, [sp, #(4*17)]
.endm

.macro	PULL_FRAME_AND_EXIT
	ldr		r0, [sp], #4				/* Get SPSR from stack */
	msr		spsr_fsxc, r0
	ldmia	sp, {r0-r14}^				/* Restore user mode registers */
	add		sp, sp, #(4*17)				/* Adjust the stack pointer */
	ldr		lr, [sp], #4				/* Pull the return address */
	movs	pc, lr						/* Return to user mode */
.endm

.text

.globl _vectors_start
_vectors_start:
	ldr		pc, _arm_reset
	ldr		pc, _arm_undefined
	ldr		pc, _arm_syscall
	ldr		pc, _arm_prefetch_abort
	ldr		pc, _arm_data_abort
	ldr		pc, _arm_reserved
	ldr		pc, _arm_irq
	ldr		pc, _arm_fiq


_arm_reset:
	.word	arm_reserved // actually reset, but not used when mapped

_arm_undefined:
	.word	arm_undefined

_arm_syscall:
	.word	arm_syscall

_arm_prefetch_abort:
	.word	arm_prefetch_abort

_arm_data_abort:
	.word	arm_data_abort

_arm_reserved:
	.word	arm_reserved

_arm_irq:
	.word	arm_irq

_arm_fiq:
	.word	arm_fiq


.globl _vectors_end
_vectors_end:

.data

/* Exception mode stacks, per CPU, aligned as required by the AAPCS: the
   handlers only keep a few registers on them before switching to SVC mode,
   but two CPUs must not share them. */
#define EXCEPTION_STACK_SIZE	256
#define EXCEPTION_STACK_CPUS	4
.balign 8
arm_exception_stacks:
	.space	EXCEPTION_STACK_CPUS * 4 * EXCEPTION_STACK_SIZE

.text

FUNCTION(arm_undefined):
	PUSH_FRAME_IN_SVC

	CALL_HANDLER_SAVING_VFP arch_arm_undefined

	PULL_FRAME_FROM_SVC_AND_EXIT
FUNCTION_END(arm_undefined)


FUNCTION(arm_syscall):
	PUSH_FRAME

	mov		r0, sp		/* iframe */
	mov		fp, r0
	mov		r4, sp
	bic		sp, sp, #7	/* the AAPCS wants 8 byte alignment */
	bl		arch_arm_syscall

	DISABLE_INTERRUPTS
	mov		sp, r4
	PULL_FRAME_AND_EXIT
FUNCTION_END(arm_syscall)


FUNCTION(arm_prefetch_abort):
#ifdef __XSCALE__
	nop					/* Make absolutely sure any pending */
	nop					/* imprecise aborts have occurred. */
#endif
	sub		lr, lr, #4	/* Adjust LR */
	PUSH_FRAME_IN_SVC

	CALL_HANDLER_SAVING_VFP arch_arm_prefetch_abort

	PULL_FRAME_FROM_SVC_AND_EXIT
FUNCTION_END(arm_prefetch_abort)


FUNCTION(arm_data_abort):
#ifdef __XSCALE__
	nop					/* Make absolutely sure any pending */
	nop					/* imprecise aborts have occurred. */
#endif
	sub		lr, lr, #8	/* Adjust LR */
	PUSH_FRAME_IN_SVC

	CALL_HANDLER_SAVING_VFP arch_arm_data_abort

	PULL_FRAME_FROM_SVC_AND_EXIT
FUNCTION_END(arm_data_abort)


FUNCTION(arm_reserved):
	b	.
FUNCTION_END(arm_reserved)


FUNCTION(arm_irq):
	sub		lr, lr, #4	/* Adjust LR */
	PUSH_FRAME_IN_SVC

	CALL_HANDLER_SAVING_VFP arch_arm_irq

	PULL_FRAME_FROM_SVC_AND_EXIT
FUNCTION_END(arm_irq)


FUNCTION(arm_fiq):
	sub		lr, lr, #4	/* Adjust LR */
	PUSH_FRAME_IN_SVC

	CALL_HANDLER_SAVING_VFP arch_arm_fiq

	PULL_FRAME_FROM_SVC_AND_EXIT
FUNCTION_END(arm_fiq)



FUNCTION(arm_vector_init):
	/* r0: the CPU number; FIQ, IRQ, abort, undefined stacks follow */
	ldr	r2, =arm_exception_stacks
	add	r2, r2, r0, lsl #10		/* 4 * EXCEPTION_STACK_SIZE per CPU */

	mrs	r1, cpsr
	bic	r1, r1, #CPSR_MODE_MASK

	/* move into modes and set initial sp */
	mov	r0, r1
	orr	r0, r0, #CPSR_MODE_FIQ
	msr	cpsr_c, r0
	add	r2, r2, #EXCEPTION_STACK_SIZE
	mov	sp, r2

	mov	r0, r1
	orr	r0, r0, #CPSR_MODE_IRQ
	msr	cpsr_c, r0
	add	r2, r2, #EXCEPTION_STACK_SIZE
	mov	sp, r2

	mov	r0, r1
	orr	r0, r0, #CPSR_MODE_ABT
	msr	cpsr_c, r0
	add	r2, r2, #EXCEPTION_STACK_SIZE
	mov	sp, r2

	mov	r0, r1
	orr	r0, r0, #CPSR_MODE_UND
	msr	cpsr_c, r0
	add	r2, r2, #EXCEPTION_STACK_SIZE
	mov	sp, r2

	/* ... and return back to supervisor mode */
	mov	r0, r1
	orr	r0, r0, #CPSR_MODE_SVC
	msr	cpsr_c, r0

	bx	lr
FUNCTION_END(arm_vector_init)

.ltorg
