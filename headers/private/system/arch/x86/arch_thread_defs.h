/*
 * Copyright 2022, The Haiku Team. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _X86_THREAD_DEFS_H
#define _X86_THREAD_DEFS_H


#include <SupportDefs.h>


#define THREAD_SYSCALLS			"thread"
#define THREAD_SET_GS_BASE		1
#define THREAD_SET_LDT_ENTRY	2
	// buffer: struct thread_ldt_entry, for the calling thread's team
#define THREAD_SET_FS_BASE		3
	// buffer: uint64, the FS base for 64-bit code (0: the thread's TLS);
	// also sets the FS selector to 0
#define THREAD_GET_FS_BASE		4
	// buffer: uint64, receives the FS base used while the selector is 0
#define THREAD_GET_GS_BASE		5
	// buffer: uint64, receives the user GS base
#define THREAD_SET_DEBUG_REGISTERS	6
	// buffer: struct thread_debug_registers, the calling thread's own
	// hardware breakpoints. One that is hit raises SIGTRAP, and the signal
	// context then holds DR6.
#define THREAD_SET_SYSCALL_DISPATCH	7
	// buffer: struct thread_syscall_dispatch, for the calling thread. As
	// Linux's PR_SET_SYSCALL_USER_DISPATCH: while on, a syscall made from
	// outside the allowed range raises SIGSYS instead of running. The signal
	// has si_code SYS_USER_DISPATCH and si_addr the address after the
	// instruction; its context has the registers as the instruction left
	// them (RIP that address, RAX the syscall number) and trap number 99,
	// so that a handler can emulate the syscall and return. Neither new
	// threads nor fork()ed teams inherit it; exec() turns it off. 64-bit
	// teams only.

// The local descriptor table of a team has this many entries.
#define THREAD_LDT_ENTRY_COUNT	8192


struct thread_ldt_entry {
	uint32	index;
	uint32	descriptor[2];
		// The raw segment descriptor, as the CPU reads it from the table. Only
		// present, writable 32-bit data segments of DPL 3 are accepted; all
		// zeros clears the entry.
};

struct thread_debug_registers {
	uint64	address[4];
		// DR0-DR3. Only those of enabled breakpoints are checked and used:
		// they must be user addresses, aligned to the breakpoint's length.
	uint64	dr7;
		// The enable bits (local and global enable mean the same) and the R/W
		// and LEN fields as in DR7; I/O breakpoints are refused. LE, GE and
		// bit 10 are ignored, any other bit must be 0. 0 removes all.
};

// thread_syscall_dispatch::mode
#define THREAD_SYSCALL_DISPATCH_OFF		0
#define THREAD_SYSCALL_DISPATCH_ON		1

// Values of the selector byte
#define THREAD_SYSCALL_DISPATCH_ALLOW	0
#define THREAD_SYSCALL_DISPATCH_BLOCK	1

struct thread_syscall_dispatch {
	uint32	mode;
	uint32	reserved;
		// must be 0
	uint64	allowed_start;
	uint64	allowed_length;
		// A syscall instruction that ends in [allowed_start, allowed_start
		// + allowed_length) always runs the syscall. Unless allowed_start is
		// 0, allowed_length must not be 0 and the sum must not overflow, as
		// on Linux. All 0 when the mode is off.
	uint64	selector;
		// 0, or the address of a byte the kernel reads at each syscall from
		// outside the range: THREAD_SYSCALL_DISPATCH_ALLOW runs it,
		// THREAD_SYSCALL_DISPATCH_BLOCK raises SIGSYS, anything else and a
		// fault reading it kill the team (SIGSYS, SIGSEGV). 0 blocks all.
};


#endif	/* _X86_THREAD_DEFS_H */
