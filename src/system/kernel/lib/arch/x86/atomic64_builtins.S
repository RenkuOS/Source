/*
 * Copyright 2026, Errata contributors.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * The 64-bit __atomic_*() library functions for the 32-bit x86 kernel.
 *
 * The kernel and its add-ons are built without x87, MMX and SSE
 * instructions, as the kernel does not save those registers when it is
 * entered (see KernelArchitectureSetup in build/jam/ArchitectureRules). The
 * compiler implements a 64-bit atomic load or store with the x87 registers
 * (fildll, fistpll) or with SSE, and without either it calls these functions
 * for every 64-bit atomic operation, the ones it would do with cmpxchg8b
 * included. SupportDefs.h's atomic_*64() are such operations.
 *
 * All of them are done with "lock cmpxchg8b", the load too: it stores the
 * value it found. The memory order arguments are ignored, every operation is
 * sequentially consistent.
 */


#include <asm_defs.h>


.text


/*	uint64 name(volatile uint64* pointer, uint64 operand, int order)
	Sets *pointer to operation(*pointer, operand); returns what *pointer was
	(fetchFirst) or what it is set to.
*/
.macro ATOMIC64_OPERATION name, low, high, invert, fetchFirst
.globl \name
.type \name, @function
.align 16
\name:
	push		%esi
	push		%ebx
	movl		12(%esp), %esi
	movl		(%esi), %eax
	movl		4(%esi), %edx
1:
	movl		%eax, %ebx
	movl		%edx, %ecx
	\low		16(%esp), %ebx
	\high		20(%esp), %ecx
.if \invert
	notl		%ebx
	notl		%ecx
.endif
	lock
	cmpxchg8b	(%esi)
		/* a failed one loads the current value */
	jnz			1b
.if !\fetchFirst
	movl		%ebx, %eax
	movl		%ecx, %edx
.endif
	pop			%ebx
	pop			%esi
	ret
.size \name, . - \name
.endm


ATOMIC64_OPERATION __atomic_fetch_add_8, addl, adcl, 0, 1
ATOMIC64_OPERATION __atomic_fetch_sub_8, subl, sbbl, 0, 1
ATOMIC64_OPERATION __atomic_fetch_and_8, andl, andl, 0, 1
ATOMIC64_OPERATION __atomic_fetch_or_8, orl, orl, 0, 1
ATOMIC64_OPERATION __atomic_fetch_xor_8, xorl, xorl, 0, 1
ATOMIC64_OPERATION __atomic_fetch_nand_8, andl, andl, 1, 1

ATOMIC64_OPERATION __atomic_add_fetch_8, addl, adcl, 0, 0
ATOMIC64_OPERATION __atomic_sub_fetch_8, subl, sbbl, 0, 0
ATOMIC64_OPERATION __atomic_and_fetch_8, andl, andl, 0, 0
ATOMIC64_OPERATION __atomic_or_fetch_8, orl, orl, 0, 0
ATOMIC64_OPERATION __atomic_xor_fetch_8, xorl, xorl, 0, 0
ATOMIC64_OPERATION __atomic_nand_fetch_8, andl, andl, 1, 0


/* uint64 __atomic_load_8(const volatile uint64* pointer, int order) */
FUNCTION(__atomic_load_8):
	push		%esi
	push		%ebx
	movl		12(%esp), %esi
	movl		(%esi), %eax
	movl		4(%esi), %edx
	movl		%eax, %ebx
	movl		%edx, %ecx
	lock
	cmpxchg8b	(%esi)
		/* Either the two halves read above were one value, and it was stored
		   again, or the current value has been loaded. */
	pop			%ebx
	pop			%esi
	ret
FUNCTION_END(__atomic_load_8)


/* void __atomic_store_8(volatile uint64* pointer, uint64 value, int order) */
FUNCTION(__atomic_store_8):
/* uint64 __atomic_exchange_8(volatile uint64* pointer, uint64 value,
	int order) */
FUNCTION(__atomic_exchange_8):
	push		%esi
	push		%ebx
	movl		12(%esp), %esi
	movl		16(%esp), %ebx
	movl		20(%esp), %ecx
	movl		(%esi), %eax
	movl		4(%esi), %edx
1:
	lock
	cmpxchg8b	(%esi)
	jnz			1b
	pop			%ebx
	pop			%esi
	ret
FUNCTION_END(__atomic_exchange_8)
FUNCTION_END(__atomic_store_8)


/* bool __atomic_compare_exchange_8(volatile uint64* pointer,
	uint64* expected, uint64 desired, int successOrder, int failureOrder) */
FUNCTION(__atomic_compare_exchange_8):
	push		%edi
	push		%esi
	push		%ebx
	movl		16(%esp), %esi
	movl		20(%esp), %edi
	movl		24(%esp), %ebx
	movl		28(%esp), %ecx
	movl		(%edi), %eax
	movl		4(%edi), %edx
	lock
	cmpxchg8b	(%esi)
	jz			1f
	movl		%eax, (%edi)
	movl		%edx, 4(%edi)
	xorl		%eax, %eax
	jmp			2f
1:
	movl		$1, %eax
2:
	pop			%ebx
	pop			%esi
	pop			%edi
	ret
FUNCTION_END(__atomic_compare_exchange_8)
