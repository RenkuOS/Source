/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

	.globl	fpu_cpuid_begin, fpu_cpuid_end
	.globl	fpu_io_begin, fpu_io_end
	.globl	fpu_setstate_begin, fpu_setstate_end
	.text
	.code64

#define TEST_END \
	movq	$0xFFFFFFFFFFFFFFFF, %rcx; \
	rdmsr;

#define LOAD_ALL_XMM(base) \
	movdqu	0x00(base), %xmm0; \
	movdqu	0x10(base), %xmm1; \
	movdqu	0x20(base), %xmm2; \
	movdqu	0x30(base), %xmm3; \
	movdqu	0x40(base), %xmm4; \
	movdqu	0x50(base), %xmm5; \
	movdqu	0x60(base), %xmm6; \
	movdqu	0x70(base), %xmm7; \
	movdqu	0x80(base), %xmm8; \
	movdqu	0x90(base), %xmm9; \
	movdqu	0xa0(base), %xmm10; \
	movdqu	0xb0(base), %xmm11; \
	movdqu	0xc0(base), %xmm12; \
	movdqu	0xd0(base), %xmm13; \
	movdqu	0xe0(base), %xmm14; \
	movdqu	0xf0(base), %xmm15

#define STORE_ALL_XMM(base) \
	movdqu	%xmm0,  0x00(base); \
	movdqu	%xmm1,  0x10(base); \
	movdqu	%xmm2,  0x20(base); \
	movdqu	%xmm3,  0x30(base); \
	movdqu	%xmm4,  0x40(base); \
	movdqu	%xmm5,  0x50(base); \
	movdqu	%xmm6,  0x60(base); \
	movdqu	%xmm7,  0x70(base); \
	movdqu	%xmm8,  0x80(base); \
	movdqu	%xmm9,  0x90(base); \
	movdqu	%xmm10, 0xa0(base); \
	movdqu	%xmm11, 0xb0(base); \
	movdqu	%xmm12, 0xc0(base); \
	movdqu	%xmm13, 0xd0(base); \
	movdqu	%xmm14, 0xe0(base); \
	movdqu	%xmm15, 0xf0(base)

/*
 * Test 1: Load XMM0..XMM15, execute 64 CPUID instructions (in-kernel VM-exits
 * inside vmx_vcpu_run/svm_vcpu_run), then store XMM0..XMM15 to 0x1100.
 */
	.align	64
fpu_cpuid_begin:
	movq	$0x1000, %rsi
	LOAD_ALL_XMM(%rsi)

	movq	$64, %r8
1:
	movl	$1, %eax
	xorl	%ecx, %ecx
	cpuid
	decq	%r8
	jnz	1b

	movq	$0x1100, %rdi
	STORE_ALL_XMM(%rdi)
	TEST_END
fpu_cpuid_end:

/*
 * Test 2: Load XMM0..XMM15, execute 64 OUTB instructions (userland VM-exits
 * returning from nvmm_vcpu_run and re-entering), then store XMM0..XMM15.
 */
	.align	64
fpu_io_begin:
	movq	$0x1000, %rsi
	LOAD_ALL_XMM(%rsi)

	movq	$64, %r8
	movq	$0x7000, %r9
	movl	$0x5a, %eax
2:
	movb	%al, (%r9)
	outb	%al, $123
	decq	%r8
	jnz	2b

	movq	$0x1100, %rdi
	STORE_ALL_XMM(%rdi)
	TEST_END
fpu_io_end:

/*
 * Test 3: Initial XMM0..XMM15 supplied via nvmm_vcpu_setstate(NVMM_X64_STATE_FPU)
 * must survive VMLAUNCH directly into guest execution.
 */
	.align	64
fpu_setstate_begin:
	movq	$0x1100, %rdi
	STORE_ALL_XMM(%rdi)
	TEST_END
fpu_setstate_end:

	.section .note.GNU-stack,"",@progbits
