/*
 * Copyright 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2012, Alex Smith, alex@alex-smith.me.uk.
 * Distributed under the terms of the MIT License.
 */


#include <asm_defs.h>

#include <thread_types.h>

#include <arch/x86/descriptors.h>
#include <arch/x86/arch_altcodepatch.h>
#include <arch/x86/arch_cpu.h>
#include <arch/x86/arch_kernel.h>

#include "asm_offsets.h"
#include "syscall_numbers.h"
#include "syscall_table.h"


// Push the remainder of the interrupt frame onto the stack.
#define PUSH_IFRAME_BOTTOM(iframeType)	\
	push	%rax;	/* orig_rax */		\
	push	%rax;						\
	push	%rbx;						\
	push	%rcx;						\
	push	%rdx;						\
	push	%rdi;						\
	push	%rsi;						\
	push	%rbp;						\
	push	%r8;						\
	push	%r9;						\
	push	%r10;						\
	push	%r11;						\
	push	%r12;						\
	push	%r13;						\
	push	%r14;						\
	push	%r15;						\
	pushq	$0;							\
	push	$iframeType;


// Restore the interrupt frame.
#define RESTORE_IFRAME()				\
	add		$16, %rsp;					\
	pop		%r15;						\
	pop		%r14;						\
	pop		%r13;						\
	pop		%r12;						\
	pop		%r11;						\
	pop		%r10;						\
	pop		%r9;						\
	pop		%r8;						\
	pop		%rbp;						\
	pop		%rsi;						\
	pop		%rdi;						\
	pop		%rdx;						\
	pop		%rcx;						\
	pop		%rbx;						\
	pop		%rax;						\
	addq	$24, %rsp;


// The macros below require R12 to contain the current thread pointer. R12 is
// callee-save so will be preserved through all function calls and only needs
// to be obtained once.

#define LOCK_THREAD_TIME()										\
	leaq	THREAD_time_lock(%r12), %rdi;						\
	call	acquire_spinlock;

#define UNLOCK_THREAD_TIME()									\
	leaq	THREAD_time_lock(%r12), %rdi;						\
	call	release_spinlock;									\

#define UPDATE_THREAD_USER_TIME()								\
	LOCK_THREAD_TIME()											\
																\
	call	system_time;										\
	movq	%rax, %r13;											\
																\
	/* thread->user_time += now - thread->last_time; */			\
	subq	THREAD_last_time(%r12), %rax;						\
	addq	%rax, THREAD_user_time(%r12);						\
																\
	/* thread->last_time = now; */								\
	movq	%r13, THREAD_last_time(%r12);						\
																\
	/* thread->in_kernel = true; */								\
	movb	$1, THREAD_in_kernel(%r12);							\
																\
	UNLOCK_THREAD_TIME()

#define UPDATE_THREAD_KERNEL_TIME()								\
	LOCK_THREAD_TIME()											\
																\
	call	system_time;										\
	movq	%rax, %r13;											\
																\
	/* thread->kernel_time += now - thread->last_time; */		\
	subq	THREAD_last_time(%r12), %rax;						\
	addq	%rax, THREAD_kernel_time(%r12);						\
																\
	/* thread->last_time = now; */								\
	movq	%r13, THREAD_last_time(%r12);						\
																\
	/* thread->in_kernel = false; */							\
	movb	$0, THREAD_in_kernel(%r12);							\
																\
	UNLOCK_THREAD_TIME()

#define STOP_USER_DEBUGGING()									\
	testl	$(THREAD_FLAGS_BREAKPOINTS_INSTALLED				\
			| THREAD_FLAGS_SINGLE_STEP), THREAD_flags(%r12);	\
	jz		1f;													\
	call	x86_exit_user_debug_at_kernel_entry;				\
  1:

#define CLEAR_FPU_STATE() \
	CODEPATCH_START \
	pxor %xmm0, %xmm0; \
	pxor %xmm1, %xmm1; \
	pxor %xmm2, %xmm2; \
	pxor %xmm3, %xmm3; \
	pxor %xmm4, %xmm4; \
	pxor %xmm5, %xmm5; \
	pxor %xmm6, %xmm6; \
	pxor %xmm7, %xmm7; \
	pxor %xmm8, %xmm8; \
	pxor %xmm9, %xmm9; \
	pxor %xmm10, %xmm10; \
	pxor %xmm11, %xmm11; \
	pxor %xmm12, %xmm12; \
	pxor %xmm13, %xmm13; \
	pxor %xmm14, %xmm14; \
	pxor %xmm15, %xmm15; \
	CODEPATCH_END(ALTCODEPATCH_TAG_CLEAR_FPU)

// The following code defines the interrupt service routines for all 256
// interrupts. It creates a block of handlers, each 16 bytes, that the IDT
// initialization code just loops through.

// Interrupt with no error code, pushes a 0 error code.
#define DEFINE_ISR(nr)					\
	.align 16;							\
	ASM_CLAC							\
	push	$0;							\
	push	$nr;						\
	jmp		intr_bottom;

// Interrupt with an error code.
#define DEFINE_ISR_E(nr)				\
	.align 16;							\
	ASM_CLAC							\
	push	$nr;						\
	jmp		intr_bottom;

// Array of interrupt service routines.
.align 16
SYMBOL(isr_array):
	// Exceptions (0-19) and reserved interrupts (20-31).
	DEFINE_ISR(0)
	.align 16
	jmp		debug_exception_entry
	DEFINE_ISR(2)
	DEFINE_ISR(3)
	DEFINE_ISR(4)
	DEFINE_ISR(5)
	DEFINE_ISR(6)
	DEFINE_ISR(7)
	DEFINE_ISR_E(8)
	DEFINE_ISR(9)
	DEFINE_ISR_E(10)
	DEFINE_ISR_E(11)
	DEFINE_ISR_E(12)
	DEFINE_ISR_E(13)
	DEFINE_ISR_E(14)
	DEFINE_ISR(15)
	DEFINE_ISR(16)
	DEFINE_ISR_E(17)
	DEFINE_ISR(18)
	DEFINE_ISR(19)
	DEFINE_ISR(20)
	DEFINE_ISR(21)
	DEFINE_ISR(22)
	DEFINE_ISR(23)
	DEFINE_ISR(24)
	DEFINE_ISR(25)
	DEFINE_ISR(26)
	DEFINE_ISR(27)
	DEFINE_ISR(28)
	DEFINE_ISR(29)
	DEFINE_ISR(30)
	DEFINE_ISR(31)

	// User-defined ISRs (32-255) - none take an error code.
	.Lintr = 32
	.rept 224
		DEFINE_ISR(.Lintr)
		.Lintr = .Lintr+1
	.endr


// The debug exception (1) starts on a stack of its own (IST 2), because it can
// arrive before the stack pointer is a kernel stack. Loading SS (mov or pop)
// holds a debug exception, such as a data watchpoint hit, until after the next
// instruction. When that instruction enters the kernel (syscall, sysenter, an
// "int n", or one that faults), the exception is delivered at the first
// instruction of that entry: in kernel mode, but before the entry could
// swapgs, and for syscall still on the user's stack. Without a stack of its
// own the CPU would push the frame on the user's stack, and in any case the
// handler would run with the user's GS.
//
// That stack is per CPU, and the handler can block, so leave it at once:
//  - From userland, continue on the thread's kernel stack, where the frame
//    would have gone without an IST stack.
//  - In kernel mode with the user's GS base, nothing can be handled yet: the
//    exception belongs to the instruction before the entry. Drop it and
//    return there. The GS base tells this apart from any kernel code: the
//    kernel's is a kernel address (bit 63 set), and userland cannot set one
//    (THREAD_SET_GS_BASE refuses it, and FSGSBASE is not enabled).
//  - In any other kernel code, continue on the interrupted stack.
STATIC_FUNCTION(debug_exception_entry):
	ASM_CLAC
	push	%rax
	push	%rcx
	// The hardware frame is at 16(%rsp): RIP, CS, RFLAGS, RSP, SS.

	testl	$3, 24(%rsp)
	jnz		.Ldebug_from_user

	// rdmsr returns the high half in %edx: bit 63 is its sign bit. pop
	// leaves the flags alone.
	push	%rdx
	movl	$IA32_MSR_GS_BASE, %ecx
	rdmsr
	testl	%edx, %edx
	pop		%rdx
	jns		.Ldebug_with_user_gs

	// Kernel code: continue on the interrupted stack.
	movq	40(%rsp), %rax
	jmp		.Ldebug_switch_stack

.Ldebug_from_user:
	swapgs
	lfence
	movq	%gs:ARCH_THREAD_syscall_rsp, %rax
	swapgs

.Ldebug_switch_stack:
	// Copy the hardware frame to the new stack, 16-byte aligned as the CPU
	// does, restore RAX and RCX, and go on like any other interrupt.
	andq	$~15, %rax
	subq	$40, %rax
	movq	16(%rsp), %rcx
	movq	%rcx, 0(%rax)
	movq	24(%rsp), %rcx
	movq	%rcx, 8(%rax)
	movq	32(%rsp), %rcx
	movq	%rcx, 16(%rax)
	movq	40(%rsp), %rcx
	movq	%rcx, 24(%rax)
	movq	48(%rsp), %rcx
	movq	%rcx, 32(%rax)
	movq	8(%rsp), %rcx
	movq	%rcx, -8(%rax)
	movq	(%rsp), %rcx
	leaq	-8(%rax), %rsp
	pop		%rax
	push	$0
	push	$1
	jmp		intr_bottom

.Ldebug_with_user_gs:
	// SYSENTER keeps TF, so a single step would trap again at the next
	// instruction (SYSCALL clears it through IA32_MSR_FMASK). RF keeps an
	// instruction breakpoint on the entry from raising the exception again.
	andq	$~X86_EFLAGS_TRAP, 32(%rsp)
	orq		$X86_EFLAGS_RESUME, 32(%rsp)
	// Clear the status of the exception we drop.
	movq	$0xffff0ff0, %rax
	movq	%rax, %dr6
	pop		%rcx
	pop		%rax
	iretq
FUNCTION_END(debug_exception_entry)


// Every return to userland with IRET goes through here, with the user GS base
// already swapped in, and IRET is one of two instructions: this one, or the
// one of x86_64_espfix_iret for a stack segment of the LDT. IRET loads CS and
// SS from the frame, and they may be selectors of the team's LDT that another
// thread has rewritten since they were checked, into a segment the register
// cannot hold, or the code segment's limit may now be below RIP. IRET then
// raises #GP in kernel mode; intr_bottom recognizes that by the two
// addresses, see .Lbad_user_iret.
SYMBOL(x86_64_user_iret):
	testb	$4, 32(%rsp)		// SS
	jnz		x86_64_espfix_iret
SYMBOL(x86_64_user_iretq):
	iretq


/*!	IRET to userland with a stack segment of the team's LDT, from
	x86_64_user_iret.

	IRET to a 16-bit stack segment loads only bits 0-15 of RSP: the others
	keep those of the stack pointer IRET ran on. On the kernel stack they would
	show userland where it is. So IRET runs on this CPU's espfix stack, a page
	mapped at an address for every value of bits 16-31 (espfix.cpp): the
	frame is copied to the one whose bits 16-31 are the user RSP's. Bits 32-63
	are those of the espfix region, which holds nothing else. A 32-bit stack
	segment of the LDT takes the same way: the entry may have become a 16-bit
	one since SS was checked.
*/
FUNCTION(x86_64_espfix_iret):
	swapgs
	push	%rax
	push	%rdi
	// The IRET frame is at 16(%rsp): RIP, CS, RFLAGS, RSP, SS.
	movq	%gs:0, %rax
	movq	THREAD_cpu(%rax), %rax
	movq	CPU_ENT_espfix_stack(%rax), %rdi
	movl	40(%rsp), %eax
	andl	$0xffff0000, %eax
	addq	%rax, %rdi
	movq	16(%rsp), %rax
	movq	%rax, 0(%rdi)
	movq	24(%rsp), %rax
	movq	%rax, 8(%rdi)
	movq	32(%rsp), %rax
	movq	%rax, 16(%rdi)
	movq	40(%rsp), %rax
	movq	%rax, 24(%rdi)
	movq	48(%rsp), %rax
	movq	%rax, 32(%rdi)
	movq	8(%rsp), %rax
	movq	%rax, -8(%rdi)
	movq	(%rsp), %rax
	movq	%rax, -16(%rdi)
	leaq	-16(%rdi), %rsp
	pop		%rdi
	pop		%rax
	swapgs
SYMBOL(x86_64_espfix_iretq):
	iretq
FUNCTION_END(x86_64_espfix_iret)


// Common interrupt handling code.
STATIC_FUNCTION(intr_bottom):
	// Coming from user-mode requires special handling.
	testl	$3, 24(%rsp)
	jnz		intr_bottom_user

	cmpq	$x86_64_user_iretq, 16(%rsp)
	je		.Lbad_user_iret
	cmpq	$x86_64_espfix_iretq, 16(%rsp)
	je		.Lbad_user_iret

	// Push the rest of the interrupt frame to the stack.
	PUSH_IFRAME_BOTTOM(IFRAME_TYPE_OTHER)
	cld

	// Frame pointer is the iframe.
	movq	%rsp, %rbp

	// Set the RF (resume flag) in RFLAGS. This prevents an instruction
	// breakpoint on the instruction we're returning to to trigger a debug
	// exception.
	orq		$X86_EFLAGS_RESUME, IFRAME_flags(%rbp)

	// Save the FPU state the interrupted kernel code may be using: x87 and
	// SSE only (gKernelXsaveMask). The other states XSAVE knows (AVX,
	// AVX-512: 2.7 kB with those, on a kernel stack of 16 kB, for every
	// interrupt and page fault nested in kernel mode) are not used by kernel
	// code, and userland's are not live here: they were saved to the thread
	// when it entered the kernel through an interrupt, and are not preserved
	// across a syscall. Kernel code that loads such state must keep
	// interrupts disabled while it is live.
	// xsave needs a 64-byte alignment
	andq	$~63, %rsp
	movq	(gKernelFPUSaveLength), %rcx
	subq	%rcx, %rsp
	leaq	(%rsp), %rdi
	shrq	$3, %rcx
	movq	$0, %rax
	rep stosq
	movl	(gKernelXsaveMask), %eax
	movl	(gKernelXsaveMask+4), %edx
	movq	%rsp, %rdi
	CODEPATCH_START
	fxsaveq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XSAVE)

	// Call the interrupt handler.
	movq	%rbp, %rdi
	movq	IFRAME_vector(%rbp), %rax
	call	*gInterruptHandlerTable(, %rax, 8)

	movl	(gKernelXsaveMask), %eax
	movl	(gKernelXsaveMask+4), %edx
	movq	%rsp, %rdi
	CODEPATCH_START
	fxrstorq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XRSTOR)
	movq	%rbp, %rsp

	// Restore the saved registers.
	RESTORE_IFRAME()

	iretq

.Lbad_user_iret:
	// IRET to userland faulted (see x86_64_user_iret): the exception is the
	// user's, as if raised by the instruction it was to return to, and the
	// GS base is the user's. Like Linux's fixup_bad_iret(): move the frame
	// IRET was given to where the CPU puts the frame of an exception from
	// userland, the top of the thread's kernel stack, with the vector and
	// error code of this one, and handle it as one. The user registers are
	// all still loaded and must stay so. Interrupts are disabled. Staying
	// where we are instead would lose stack on every fault that repeats.
	swapgs
	lfence
	push	%rax
	push	%rcx
	// The hardware frame of this exception is at 32(%rsp): RIP, CS, RFLAGS,
	// RSP (the frame IRET was given), SS; the vector and error code at
	// 16(%rsp) and 24(%rsp).
	movq	%gs:ARCH_THREAD_syscall_rsp, %rax
	andq	$~15, %rax
	subq	$40, %rax
	movq	56(%rsp), %rcx
	// The new place is above the old one, the same, or (after a fault in
	// x86_64_espfix_iret) in another region: copying from the top is safe.
	pushq	32(%rcx)
	popq	32(%rax)
	pushq	24(%rcx)
	popq	24(%rax)
	pushq	16(%rcx)
	popq	16(%rax)
	pushq	8(%rcx)
	popq	8(%rax)
	pushq	(%rcx)
	popq	(%rax)
	pushq	24(%rsp)
	popq	-8(%rax)
	pushq	16(%rsp)
	popq	-16(%rax)
	// Switch to it, restoring RAX and RCX.
	movq	8(%rsp), %rcx
	movq	%rcx, -24(%rax)
	movq	(%rsp), %rcx
	leaq	-24(%rax), %rsp
	pop		%rax
	swapgs
	jmp		intr_bottom_user
FUNCTION_END(intr_bottom)


// Handler for an interrupt that occurred in user-mode.
STATIC_FUNCTION(intr_bottom_user):
	// Load the kernel GS segment base.
	swapgs
	lfence

	// Push the rest of the interrupt frame to the stack.
	PUSH_IFRAME_BOTTOM(IFRAME_TYPE_OTHER)
	cld

	// Frame pointer is the iframe.
	movq	%rsp, %rbp
	andq	$~15, %rsp

	// Get thread pointer.
	movq	%gs:0, %r12

	movl	(gXsaveMask), %eax
	movl	(gXsaveMask+4), %edx
	leaq	THREAD_user_fpu_state(%r12), %rdi
	CODEPATCH_START
	fxsaveq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XSAVE)
	movq	%rdi, IFRAME_fpu(%rbp)

	// Set the RF (resume flag) in RFLAGS for a fault. This prevents an
	// instruction breakpoint on the instruction we're returning to to trigger
	// a debug exception. Not where the thread returns to the next instruction,
	// which RF would make skip a breakpoint: after a hardware interrupt
	// (vectors 32 and up) or an NMI (2), which come between two instructions,
	// and after the traps #BP (3, int3) and #OF (4, into). A debug exception
	// (1) sets RF itself, if an instruction breakpoint raised it.
	movq	IFRAME_vector(%rbp), %rax
	cmpq	$32, %rax
	jae		2f
	subq	$1, %rax
	cmpq	$3, %rax
	jbe		2f
	orq		$X86_EFLAGS_RESUME, IFRAME_flags(%rbp)
2:

	STOP_USER_DEBUGGING()
	UPDATE_THREAD_USER_TIME()

	// Call the interrupt handler.
	movq	%rbp, %rdi
	movq	IFRAME_vector(%rbp), %rax
	call	*gInterruptHandlerTable(, %rax, 8)

	// If there are no signals pending or we're not debugging, we can avoid
	// most of the work here, just need to update the kernel time.
	testl	$(THREAD_FLAGS_DEBUGGER_INSTALLED | THREAD_FLAGS_SIGNALS_PENDING \
			| THREAD_FLAGS_DEBUG_THREAD | THREAD_FLAGS_BREAKPOINTS_DEFINED \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP) \
			, THREAD_flags(%r12)
	jnz		.Lkernel_exit_work

	cli

	UPDATE_THREAD_KERNEL_TIME()

	movl	(gXsaveMask), %eax
	movl	(gXsaveMask+4), %edx
	leaq	THREAD_user_fpu_state(%r12), %rdi
	CODEPATCH_START
	fxrstorq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XRSTOR)
	movq	%rbp, %rsp

	// Restore the saved registers.
	RESTORE_IFRAME()

	// Restore the previous GS base and return.
	swapgs
	jmp		x86_64_user_iret

.Lkernel_exit_work:
	// Slow path for return to userland.

	// Do we need to handle signals?
	testl	$(THREAD_FLAGS_SIGNALS_PENDING | THREAD_FLAGS_DEBUG_THREAD \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP) \
			, THREAD_flags(%r12)
	jnz		.Lkernel_exit_handle_signals
	cli
	call	thread_at_kernel_exit_no_signals

.Lkernel_exit_work_done:
	// Install breakpoints, if defined.
	testl	$THREAD_FLAGS_BREAKPOINTS_DEFINED, THREAD_flags(%r12)
	jz		1f
	movq	%rbp, %rdi
	call	x86_init_user_debug_at_kernel_exit
1:
	movl	(gXsaveMask), %eax
	movl	(gXsaveMask+4), %edx
	leaq	THREAD_user_fpu_state(%r12), %rdi
	CODEPATCH_START
	fxrstorq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XRSTOR)
	movq	%rbp, %rsp

	// Restore the saved registers.
	RESTORE_IFRAME()

	// Restore the previous GS base and return.
	swapgs
	jmp		x86_64_user_iret

.Lkernel_exit_handle_signals:
	// thread_at_kernel_exit requires interrupts to be enabled, it will disable
	// them after.
	sti
	call	thread_at_kernel_exit
	// The thread was interrupted in userland, not in a syscall: there is
	// nothing to restart. handle_signals() still asks for it when it takes
	// the thread for one in sigsuspend() (it may be just before restarting
	// it), and a flag left behind rewinds whatever comes next, the next
	// syscall (run twice) or a signal frame's instruction pointer (two bytes
	// into the instruction before it).
	lock
	andl	$~THREAD_FLAGS_RESTART_SYSCALL, THREAD_flags(%r12)
	jmp		.Lkernel_exit_work_done
FUNCTION_END(intr_bottom_user)


// SYSCALL entry point.
FUNCTION(x86_64_syscall_entry):
	// Upon entry, RSP still points at the user stack.  Load the kernel GS
	// segment base address, which points at the current thread's arch_thread
	// structure. This contains our kernel stack pointer and a temporary
	// scratch space to store the user stack pointer in before we can push it
	// to the stack.
	swapgs
	movq	%rsp, %gs:ARCH_THREAD_user_rsp
	movq	%gs:ARCH_THREAD_syscall_rsp, %rsp

	// The following pushes de-align the stack by 8 bytes, so account for that first.
	sub 	$8, %rsp

	// Set up an iframe on the stack (R11 = saved RFLAGS, RCX = saved RIP).
	push	$USER_DATA_SELECTOR			// ss
	push	%gs:ARCH_THREAD_user_rsp	// rsp
	push	%r11						// flags
	push	$USER_CODE_SELECTOR			// cs
	push	%rcx						// ip
	push	$0							// error_code
	push	$99							// vector
	PUSH_IFRAME_BOTTOM(IFRAME_TYPE_SYSCALL)
	cld

	// Frame pointer is the iframe.
	movq	%rsp, %rbp

	// Preserve call number (R14 is callee-save), get thread pointer.
	movq	%rax, %r14
	movq	%gs:0, %r12

	STOP_USER_DEBUGGING()
	UPDATE_THREAD_USER_TIME()

	// No longer need interrupts disabled.
	sti

	// Check whether the syscall number is valid.
	cmpq	$SYSCALL_COUNT, %r14
	jae		.Lsyscall_return

	// Get the system call table entry. Note I'm hardcoding the shift because
	// sizeof(syscall_info) is 16 and scale factors of 16 aren't supported,
	// so can't just do leaq kSyscallInfos(, %rax, SYSCALL_INFO_sizeof).
	movq	%r14, %rax
	shlq	$4, %rax
	leaq	kSyscallInfos(, %rax, 1), %rax

	// Check the number of call arguments, greater than 6 (6 * 8 = 48) requires
	// a stack copy.
	movq	SYSCALL_INFO_parameter_size(%rax), %rcx
	cmpq	$48, %rcx
	ja		.Lsyscall_stack_args

.Lperform_syscall:
	testl	$THREAD_FLAGS_SYSCALL_FILTERED, THREAD_flags(%r12)
	jnz		.Lsyscall_filter

.Lsyscall_filter_done:
	testl	$THREAD_FLAGS_DEBUGGER_INSTALLED, THREAD_flags(%r12)
	jnz		.Lpre_syscall_debug

.Lpre_syscall_debug_done:
	// Restore the arguments from the iframe. UPDATE_THREAD_USER_TIME() makes
	// 2 function calls which means they may have been overwritten. Note that
	// argument 4 is in R10 on the frame rather than RCX as RCX is used by
	// SYSCALL.
	movq	IFRAME_di(%rbp), %rdi
	movq	IFRAME_si(%rbp), %rsi
	movq	IFRAME_dx(%rbp), %rdx
	movq	IFRAME_r10(%rbp), %rcx
	movq	IFRAME_r8(%rbp), %r8
	movq	IFRAME_r9(%rbp), %r9

	// TODO: pre-syscall tracing

	// Call the function and save its return value.
	call	*SYSCALL_INFO_function(%rax)
	movq	%rax, IFRAME_ax(%rbp)

	// TODO: post-syscall tracing

.Lsyscall_return:
	// Restore the original stack pointer and return.
	movq	%rbp, %rsp

	// Clear the restarted flag.
	testl	$THREAD_FLAGS_SYSCALL_RESTARTED, THREAD_flags(%r12)
	jz		2f
1:
	movl	THREAD_flags(%r12), %eax
	movl	%eax, %edx
	andl	$~THREAD_FLAGS_SYSCALL_RESTARTED, %edx
	lock
	cmpxchgl	%edx, THREAD_flags(%r12)
	jnz		1b
2:
	testl	$(THREAD_FLAGS_DEBUGGER_INSTALLED | THREAD_FLAGS_SIGNALS_PENDING \
			| THREAD_FLAGS_DEBUG_THREAD | THREAD_FLAGS_BREAKPOINTS_DEFINED \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP | THREAD_FLAGS_RESTART_SYSCALL) \
			, THREAD_flags(%r12)
	jnz		.Lpost_syscall_work

	cli

	UPDATE_THREAD_KERNEL_TIME()

	// If we've just restored a signal frame, use the IRET path.
	cmpq	$SYSCALL_RESTORE_SIGNAL_FRAME, %r14
	je		.Lrestore_fpu

	CLEAR_FPU_STATE()

	// Restore the iframe and RCX/R11 for SYSRET.
	RESTORE_IFRAME()
	pop		%rcx
	addq	$8, %rsp
	pop		%r11
	pop		%rsp

	// Restore previous GS base and return.
	swapgs
	sysretq

.Lsyscall_filter:
	// The team has restricted its syscalls (restrict_syscalls()).
	// syscall_filter_check() takes a block of arguments, like
	// user_debug_pre_syscall below, and returns B_OK or the error to return
	// instead of making the call.
	push	IFRAME_r9(%rbp)
	push	IFRAME_r8(%rbp)
	push	IFRAME_r10(%rbp)
	push	IFRAME_dx(%rbp)
	push	IFRAME_si(%rbp)
	push	IFRAME_di(%rbp)
	movq	%r14, %rdi				// syscall number
	movq	%rsp, %rsi
	push	%rax					// syscall table entry
	subq	$8, %rsp
	call	syscall_filter_check
	addq	$8, %rsp
	movslq	%eax, %rdx
	pop		%rax
	addq	$48, %rsp
	testq	%rdx, %rdx
	jz		.Lsyscall_filter_done
	movq	%rdx, IFRAME_ax(%rbp)
	jmp		.Lsyscall_return

.Lpre_syscall_debug:
	// user_debug_pre_syscall expects a pointer to a block of arguments, need
	// to push the register arguments onto the stack.
	push	IFRAME_r9(%rbp)
	push	IFRAME_r8(%rbp)
	push	IFRAME_r10(%rbp)
	push	IFRAME_dx(%rbp)
	push	IFRAME_si(%rbp)
	push	IFRAME_di(%rbp)
	movq	%r14, %rdi				// syscall number
	movq	%rsp, %rsi
	subq	$8, %rsp
	push	%rax
	call	user_debug_pre_syscall
	pop		%rax
	addq	$56, %rsp
	jmp		.Lpre_syscall_debug_done

.Lpost_syscall_work:
	testl	$THREAD_FLAGS_DEBUGGER_INSTALLED, THREAD_flags(%r12)
	jz		1f

	// Post-syscall debugging. Same as above, need a block of arguments.
	push	IFRAME_r9(%rbp)
	push	IFRAME_r8(%rbp)
	push	IFRAME_r10(%rbp)
	push	IFRAME_dx(%rbp)
	push	IFRAME_si(%rbp)
	push	IFRAME_di(%rbp)
	movq	%r14, %rdi				// syscall number
	movq	%rsp, %rsi
	movq	IFRAME_ax(%rbp), %rdx	// return value
	call	user_debug_post_syscall
	addq	$48, %rsp
1:
	// Do we need to handle signals?
	testl	$(THREAD_FLAGS_SIGNALS_PENDING | THREAD_FLAGS_DEBUG_THREAD \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP) \
			, THREAD_flags(%r12)
	jnz		.Lpost_syscall_handle_signals
	cli
	call	thread_at_kernel_exit_no_signals

.Lpost_syscall_work_done:
	// Handle syscall restarting.
	testl	$THREAD_FLAGS_RESTART_SYSCALL, THREAD_flags(%r12)
	jz		1f
	movq	%rsp, %rdi
	call	x86_restart_syscall
1:
	// Install breakpoints, if defined.
	testl	$THREAD_FLAGS_BREAKPOINTS_DEFINED, THREAD_flags(%r12)
	jz		1f
	movq	%rbp, %rdi
	call	x86_init_user_debug_at_kernel_exit
1:
	// On this return path it is possible that the frame has been modified,
	// for example to execute a signal handler. In this case it is safer to
	// return via IRET.
	// Back from a signal handler, the interrupted code gets the FPU state
	// arch_restore_signal_frame() restored, as on the fast path, also when
	// there was more to do on the way out: cleared registers would be lost
	// ones when the signal had interrupted it rather than a syscall.
	cmpq	$SYSCALL_RESTORE_SIGNAL_FRAME, %r14
	je		.Lrestore_fpu
	CLEAR_FPU_STATE()
	jmp .Liret

.Lrestore_fpu:
	movq	IFRAME_fpu(%rbp), %rdi

	movl	(gXsaveMask), %eax
	movl	(gXsaveMask+4), %edx
	CODEPATCH_START
	fxrstorq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XRSTOR)
.Liret:
	// Restore the saved registers.
	RESTORE_IFRAME()

	// Restore the previous GS base and return.
	swapgs
	jmp		x86_64_user_iret

.Lpost_syscall_handle_signals:
	call	thread_at_kernel_exit
	jmp		.Lpost_syscall_work_done

.Lsyscall_stack_args:
	// Some arguments are on the stack, work out what we need to copy. 6
	// arguments (48 bytes) are already in registers.
	// RAX = syscall table entry address, RCX = argument size.
	subq	$48, %rcx

	// Get the address to copy from.
	movq	IFRAME_user_sp(%rbp), %rsi
	addq	$8, %rsi
	movabs	$(USER_BASE + USER_SIZE), %rdx
	cmp		%rdx, %rsi
	jae		.Lbad_syscall_args

	// Make space on the stack.
	subq	%rcx, %rsp
	andq	$~15, %rsp
	movq	%rsp, %rdi

	// Set a fault handler.
	movq	$.Lbad_syscall_args, THREAD_fault_handler(%r12)

	ASM_STAC

	// Copy them by quadwords.
	shrq	$3, %rcx
	rep
	movsq
	ASM_CLAC
	movq	$0, THREAD_fault_handler(%r12)

	// Perform the call.
	jmp		.Lperform_syscall

.Lbad_syscall_args:
	movq	$0, THREAD_fault_handler(%r12)
	movq	%rbp, %rsp
	jmp		.Lsyscall_return
FUNCTION_END(x86_64_syscall_entry)


/*!	SYSCALL from 32-bit code in a kernel without ia32 support (CSTAR, see
	init_syscall_registers()). The CPU enters it in kernel mode, but still on
	the user stack and with the user GS base, so it must use neither. It
	returns to the caller at once with SYSRET in 32-bit operand size, which
	takes the return EIP from ECX and RFLAGS from R11, where SYSCALL put them.
	Interrupts are masked on entry (IA32_MSR_FMASK).
*/
FUNCTION(x86_64_syscall32_unsupported):
	sysretl
FUNCTION_END(x86_64_syscall32_unsupported)


/*!	\fn void x86_return_to_userland(iframe* frame)
	\brief Returns to the userland environment given by \a frame.

	Before returning to userland all potentially necessary kernel exit work is
	done.

	\a frame must point to a location somewhere on the caller's stack (e.g. a
	local variable).
	The function must be called with interrupts disabled.

	\param frame The iframe defining the userland environment.
*/
FUNCTION(x86_return_to_userland):
	movq	%rdi, %rbp
	movq	%rbp, %rsp

	// Perform kernel exit work.
	movq	%gs:0, %r12
	testl	$(THREAD_FLAGS_DEBUGGER_INSTALLED | THREAD_FLAGS_SIGNALS_PENDING \
			| THREAD_FLAGS_DEBUG_THREAD | THREAD_FLAGS_BREAKPOINTS_DEFINED \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP) \
			, THREAD_flags(%r12)
	jnz		.Luserland_return_work

	UPDATE_THREAD_KERNEL_TIME()

	CLEAR_FPU_STATE()

	// Restore the frame and return.
	RESTORE_IFRAME()
	swapgs
	jmp		x86_64_user_iret
.Luserland_return_work:
	// Slow path for return to userland.

	// Do we need to handle signals?
	testl	$(THREAD_FLAGS_SIGNALS_PENDING | THREAD_FLAGS_DEBUG_THREAD \
			| THREAD_FLAGS_TRAP_FOR_CORE_DUMP) \
			, THREAD_flags(%r12)
	jnz		.Luserland_return_handle_signals
	cli
	call	thread_at_kernel_exit_no_signals

.Luserland_return_work_done:
	// Install breakpoints, if defined.
	testl	$THREAD_FLAGS_BREAKPOINTS_DEFINED, THREAD_flags(%r12)
	jz		1f
	movq	%rbp, %rdi
	call	x86_init_user_debug_at_kernel_exit
1:
	CLEAR_FPU_STATE()

	// Restore the frame and return.
	RESTORE_IFRAME()
	swapgs
	jmp		x86_64_user_iret
.Luserland_return_handle_signals:
	// thread_at_kernel_exit requires interrupts to be enabled, it will disable
	// them after.
	sti
	call	thread_at_kernel_exit
	jmp		.Luserland_return_work_done
FUNCTION_END(x86_return_to_userland)
