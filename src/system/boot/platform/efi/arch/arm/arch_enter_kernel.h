/*
 * Copyright 2026, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */
#ifndef ARCH_ENTER_KERNEL_H
#define ARCH_ENTER_KERNEL_H


// layout of arch_enter_kernel_parameters in entry.S
#define ENTER_KERNEL_TTBR		0
#define ENTER_KERNEL_ARGS		4
#define ENTER_KERNEL_ENTRY		8
#define ENTER_KERNEL_GO			12
#define ENTER_KERNEL_STACKS		16	// 4 words
#define ENTER_KERNEL_DIAGNOSTIC	32	// Cortex-A9 diagnostic bits to set, or 0
#define ENTER_KERNEL_STARTED	64	// 4 words, own cache line
#define ENTER_KERNEL_MAX_CPUS	4


#endif	// ARCH_ENTER_KERNEL_H
