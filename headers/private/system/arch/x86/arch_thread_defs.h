/*
 * Copyright 2022, The Haiku Team. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _X86_THREAD_DEFS_H
#define _X86_THREAD_DEFS_H


#include <SupportDefs.h>


#define THREAD_SYSCALLS			"thread"
#define THREAD_SET_GS_BASE		1
	// buffer: uint64, the GS base for 64-bit code; also sets the GS selector
	// to 0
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

// The local descriptor table of a team has this many entries.
#define THREAD_LDT_ENTRY_COUNT	8192


struct thread_ldt_entry {
	uint32	index;
	uint32	descriptor[2];
		// The raw segment descriptor, as the CPU reads it from the table: a
		// present segment of DPL 3, either code (16- or 32-bit, readable or
		// execute-only, not conforming, not 64-bit) or data (read-only or
		// writable, expanding up or down; 16-bit only when read-only). Any
		// base and limit. All zeros clears the entry, which then is all
		// zeros, as one never set: loading its selector faults, and LSL,
		// LAR, VERR and VERW fail on it. An entry may be set again or
		// cleared while threads hold its selector: the kernel loads the null
		// selector instead of one that no longer fits a register, and an
		// IRET that faults on CS or SS becomes the thread's #GP.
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


#endif	/* _X86_THREAD_DEFS_H */
