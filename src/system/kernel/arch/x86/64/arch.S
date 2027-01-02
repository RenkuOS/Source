/*
 * Copyright 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2012, Alex Smith, alex@alex-smith.me.uk.
 * Copyright 2003-2007, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Rene Gollent, rene@gollent.com.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2001, Travis Geiselbrecht. All rights reserved.
 * Copyright 2002, Michael Noisternig. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <asm_defs.h>

#include <arch/x86/arch_altcodepatch.h>
#include <arch/x86/arch_cpu.h>

#include "asm_offsets.h"
#include "syscall_numbers.h"


.text


/* addr_t x86_get_stack_frame(); */
FUNCTION(x86_get_stack_frame):
	mov		%rbp, %rax
	ret
FUNCTION_END(x86_get_stack_frame)


/* void x86_64_thread_entry(); */
FUNCTION(x86_64_thread_entry):
	// Get thread pointer.
	pop		%r12

	// Reset FPU state.
	movl	(gXsaveMask), %eax
	movl	(gXsaveMask+4), %edx
	leaq	THREAD_user_fpu_state(%r12), %rdi
	CODEPATCH_START
	fxrstorq	(%rdi)
	CODEPATCH_END(ALTCODEPATCH_TAG_XRSTOR)

	xorq	%rbp, %rbp

	movq	%rsp, %rax
	addq	$16, %rsp
	andq	$0xfffffffffffffff0, %rsp
	subq	$8, %rsp

	movq	8(%rax), %rdi
	jmp		*(%rax)
FUNCTION_END(x86_64_thread_entry)


/* thread exit stub */
.align 8
FUNCTION(x86_userspace_thread_exit):
	movq	%rax, %rdi
	movq	$SYSCALL_EXIT_THREAD, %rax
	syscall
.align 8
FUNCTION_END(x86_userspace_thread_exit)
SYMBOL(x86_end_userspace_thread_exit):


null_idt_descr:
	.word	0
	.quad	0

FUNCTION(x86_reboot):
	lidt	null_idt_descr
	int		$0
done:
	jmp		done
FUNCTION_END(x86_reboot)


/*!	\fn void arch_debug_call_with_fault_handler(cpu_ent* cpu,
		jmp_buf jumpBuffer, void (*function)(void*), void* parameter)

	Called by debug_call_with_fault_handler() to do the dirty work of setting
	the fault handler and calling the function. If the function causes a page
	fault, the arch_debug_call_with_fault_handler() calls longjmp() with the
	given \a jumpBuffer. Otherwise it returns normally.

	debug_call_with_fault_handler() has already saved the CPU's fault_handler
	and fault_handler_stack_pointer and will reset them later, so
	arch_debug_call_with_fault_handler() doesn't need to care about it.

	\param cpu The \c cpu_ent for the current CPU.
	\param jumpBuffer Buffer to be used for longjmp().
	\param function The function to be called.
	\param parameter The parameter to be passed to the function to be called.
*/
FUNCTION(arch_debug_call_with_fault_handler):
	push	%rbp
	movq	%rsp, %rbp

	// Preserve the jump buffer address for the fault return.
	push	%rsi
	// Align the stack before calling the function.
	subq	$8, %rsp

	// Set fault handler address, and fault handler stack pointer address. We
	// don't need to save the previous values, since that's done by the caller.
	movq	$.L_debug_call_fault_handler, CPU_ENT_fault_handler(%rdi)
	movq	%rbp, CPU_ENT_fault_handler_stack_pointer(%rdi)

	// Call the function.
	movq	%rcx, %rdi
	call	*%rdx

	// Regular return.
	movq	%rbp, %rsp
	pop		%rbp
	ret

.L_debug_call_fault_handler:
	// Fault -- return via longjmp(jumpBuffer, 1)
	movq	%rbp, %rsp
	movq	-8(%rsp), %rdi
	movq	$1, %rsi
	call	longjmp
FUNCTION_END(arch_debug_call_with_fault_handler)


/*!	Load a user segment register in kernel mode. The selector is one userland
	held, which may name an entry of the team's LDT that another thread has
	rewritten since into one the register cannot hold. The "movw" then raises
	#GP, and x86_64_general_protection_fault() sets RDI to 0 and returns to
	it, so the register gets the null selector instead. No other instruction
	between x86_64_user_segment_loads and x86_64_user_segment_loads_end may
	fault.
*/
SYMBOL(x86_64_user_segment_loads):

/* void x86_64_load_user_ds(uint16 selector); */
FUNCTION(x86_64_load_user_ds):
	movw	%di, %ds
	ret
FUNCTION_END(x86_64_load_user_ds)

/* void x86_64_load_user_es(uint16 selector); */
FUNCTION(x86_64_load_user_es):
	movw	%di, %es
	ret
FUNCTION_END(x86_64_load_user_es)

/* void x86_64_load_user_fs(uint16 selector); */
FUNCTION(x86_64_load_user_fs):
	movw	%di, %fs
	ret
FUNCTION_END(x86_64_load_user_fs)

/*!	uint64 x86_64_load_user_gs(uint16 selector);
	Loads a user GS selector in kernel mode. That replaces the GS base, which
	in kernel mode is the kernel's: this puts the kernel's back and returns the
	base the load gave, for the caller to install as the user GS base.
	Interrupts must be disabled.
*/
FUNCTION(x86_64_load_user_gs):
	movl	$IA32_MSR_GS_BASE, %ecx
	rdmsr
	movl	%eax, %esi
	movl	%edx, %r8d
	movw	%di, %gs
	rdmsr
	shlq	$32, %rdx
	orq		%rax, %rdx
	movq	%rdx, %r9
	movl	%esi, %eax
	movl	%r8d, %edx
	wrmsr
	movq	%r9, %rax
	ret
FUNCTION_END(x86_64_load_user_gs)

SYMBOL(x86_64_user_segment_loads_end):
