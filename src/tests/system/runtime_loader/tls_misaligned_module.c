/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	The TLS module for tls_misaligned_test.c. read_misaligned() reads a TLS
	variable through __tls_get_addr() with the stack 8 bytes off its 16-byte
	alignment, as GCC emits the call between the pushes of another call's
	stack arguments.
*/


__thread int gValue = 42;

int read_misaligned(void);

__asm__(
	".text\n"
	".globl read_misaligned\n"
	".type read_misaligned, @function\n"
	"read_misaligned:\n"
	"	push %rbp\n"
	"	mov %rsp, %rbp\n"
	"	sub $8, %rsp\n"
		// the general-dynamic TLS sequence, padded as the linker expects
	"	.byte 0x66\n"
	"	leaq gValue@tlsgd(%rip), %rdi\n"
	"	.value 0x6666\n"
	"	rex64\n"
	"	call __tls_get_addr@PLT\n"
	"	mov (%rax), %eax\n"
	"	leave\n"
	"	ret\n");
