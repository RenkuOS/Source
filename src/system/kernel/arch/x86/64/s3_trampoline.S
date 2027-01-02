/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <asm_defs.h>
#include <arch/x86/descriptors.h>

#include "s3_context.h"

.text

.globl x86_64_s3_trampoline
.globl x86_64_s3_trampoline_32
.globl x86_64_s3_trampoline_64
.globl x86_64_s3_trampoline_end

.balign 16
.code16
x86_64_s3_trampoline:
	cli
	cld
	movw	%cs, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %ss
	movw	$0x0ff0, %sp

	xorl	%ebx, %ebx
	movw	%cs, %bx
	shll	$4, %ebx

	movw	$S3_HDR_OFFSET, %si
	lgdtl	(%si)

	movl	%cr0, %eax
	orl		$0x01, %eax
	movl	%eax, %cr0

	pushl	$0x08
	pushl	S3_HDR_ENTRY_32(%si)
	.byte	0x66
.code32
	lret

x86_64_s3_trampoline_32:
	movw	$0x10, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %fs
	movw	%ax, %gs
	movw	%ax, %ss
	leal	0x0ff0(%ebx), %esp
	leal	S3_HDR_OFFSET(%ebx), %esi

	movl	%cr4, %eax
	orl		$(1 << 5) | (1 << 7), %eax
	movl	%eax, %cr4

	movl	S3_HDR_TEMP_PML4(%esi), %eax
	movl	%eax, %cr3

	movl	$0xc0000080, %ecx
	rdmsr
	orl		S3_HDR_EFER_MASK(%esi), %eax
	wrmsr

	movl	%cr0, %eax
	orl		$(1 << 31), %eax
	movl	%eax, %cr0

	pushl	$0x18
	pushl	S3_HDR_ENTRY_64(%esi)
	lret

.align 8
.code64
x86_64_s3_trampoline_64:
	movq	S3_HDR_CONTEXT_PTR(%rsi), %rdi
	movq	S3_HDR_RESTORE_FN(%rsi), %rax
	jmp		*%rax
x86_64_s3_trampoline_end:

.macro SAVE_S3_CONTEXT
	movq	%rbx, S3_CTX_RBX(%rdi)
	movq	%rbp, S3_CTX_RBP(%rdi)
	movq	%r12, S3_CTX_R12(%rdi)
	movq	%r13, S3_CTX_R13(%rdi)
	movq	%r14, S3_CTX_R14(%rdi)
	movq	%r15, S3_CTX_R15(%rdi)
	movq	(%rsp), %rax
	movq	%rax, S3_CTX_RIP(%rdi)
	leaq	8(%rsp), %rax
	movq	%rax, S3_CTX_RSP(%rdi)
	pushfq
	popq	%rax
	movq	%rax, S3_CTX_RFLAGS(%rdi)
	movq	%cr0, %rax
	movq	%rax, S3_CTX_CR0(%rdi)
	movq	%cr3, %rax
	movq	%rax, S3_CTX_CR3(%rdi)
	movq	%cr4, %rax
	movq	%rax, S3_CTX_CR4(%rdi)
	sgdtq	S3_CTX_GDTR(%rdi)
	sidtq	S3_CTX_IDTR(%rdi)
	strw	S3_CTX_TR(%rdi)
.endm

FUNCTION(x86_64_s3_save_and_sleep):
	SAVE_S3_CONTEXT
	movq	%rsi, %rax
	movq	%rdx, %rdi
	call	*%rax
	ret
FUNCTION_END(x86_64_s3_save_and_sleep)

FUNCTION(x86_64_s3_save_ap_context):
	SAVE_S3_CONTEXT
	movl	$1, %eax
	ret
FUNCTION_END(x86_64_s3_save_ap_context)

FUNCTION(x86_64_s3_restore_context):
	/* Switch to the kernel stack before CR3 drops the low identity map. */
	movq	S3_CTX_RSP(%rdi), %rsp
	/* Restore CR4 before CR3 for PCIDE safety; never restore CR4.VMXE
	 * before IA32_FEATURE_CONTROL / VMXON are re-initialized. */
	movq	S3_CTX_CR4(%rdi), %rax
	andq	$~(1 << 13), %rax
	movq	%rax, %cr4
	movq	S3_CTX_CR3(%rdi), %rax
	movq	%rax, %cr3
	movq	S3_CTX_CR0(%rdi), %rax
	movq	%rax, %cr0

	lgdtq	S3_CTX_GDTR(%rdi)
	lidtq	S3_CTX_IDTR(%rdi)

	pushq	$KERNEL_CODE_SELECTOR
	leaq	1f(%rip), %rax
	pushq	%rax
	lretq
1:
	movw	$KERNEL_DATA_SELECTOR, %ax
	movw	%ax, %ss
	xorw	%ax, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %fs
	movw	%ax, %gs

	/* Immediately restore IA32_MSR_GS_BASE cleared by mov %ax, %gs. */
	movl	$0xc0000101, %ecx
	movl	S3_CTX_GS_BASE(%rdi), %eax
	movl	S3_CTX_GS_BASE+4(%rdi), %edx
	wrmsr

	ltrw	S3_CTX_TR(%rdi)

	movq	S3_CTX_RSP(%rdi), %rsp
	movq	S3_CTX_RBX(%rdi), %rbx
	movq	S3_CTX_RBP(%rdi), %rbp
	movq	S3_CTX_R12(%rdi), %r12
	movq	S3_CTX_R13(%rdi), %r13
	movq	S3_CTX_R14(%rdi), %r14
	movq	S3_CTX_R15(%rdi), %r15
	pushq	S3_CTX_RFLAGS(%rdi)
	popfq
	xorl	%eax, %eax
	jmp		*S3_CTX_RIP(%rdi)
FUNCTION_END(x86_64_s3_restore_context)
