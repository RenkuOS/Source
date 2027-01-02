/*
 * Copyright 2018, Jaroslaw Pelczar <jarek@jpelczar.com>
 * Distributed under the terms of the MIT License.
 */
#ifndef _KERNEL_ARCH_ARM64_ARCH_USER_DEBUGGER_H_
#define _KERNEL_ARCH_ARM64_ARCH_USER_DEBUGGER_H_


// "brk #0"; there is no hardware breakpoint support yet, so
// DEBUG_MAX_BREAKPOINTS stays 0
#define DEBUG_SOFTWARE_BREAKPOINT		kARM64SoftwareBreakpoint
#define DEBUG_SOFTWARE_BREAKPOINT_SIZE	4


struct arch_team_debug_info {
};


struct arch_thread_debug_info {
};


extern const uint8 kARM64SoftwareBreakpoint[DEBUG_SOFTWARE_BREAKPOINT_SIZE];


#endif /* _KERNEL_ARCH_ARM64_ARCH_USER_DEBUGGER_H_ */
