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
#define THREAD_SET_TSC_TRAP			8
	// buffer: uint32, 1 makes RDTSC and RDTSCP of the calling thread fault
	// in userland (a general protection fault, trap 13, with the instruction
	// pointer at the instruction), 0 lets them run again. exec() resets it,
	// fork() keeps it, a new thread starts without it. libroot's
	// system_time() reads the TSC, so the thread must not call it (nor
	// anything that does) while this is set.
#define THREAD_SET_CPUID_FAULTING	9
	// buffer: uint32, 1 makes CPUID of the calling thread fault in userland
	// in the same way, 0 lets it run again; B_NOT_SUPPORTED if the CPU
	// cannot. Inherited and reset like THREAD_SET_TSC_TRAP. libroot's
	// get_cpuid() executes CPUID, so the same holds for it.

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


#endif	/* _X86_THREAD_DEFS_H */
