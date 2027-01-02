/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef KERNEL_BOOT_BOOT_TIMELINE_H
#define KERNEL_BOOT_BOOT_TIMELINE_H


/*!	Boot timeline: the time of a few boot milestones in the boot loader and in
	the kernel, printed once to the syslog as "boot_timeline: <name> <us>"
	lines when the "boot_timeline" safemode or kernel driver setting is on.

	Only arm64 records them: there the EFI boot loader reads the same counter
	as the kernel's system_time() (the loader sets CNTVOFF_EL2 to 0 before it
	enters the kernel), so the loader's and the kernel's values are on one
	clock and need no kernel_args field. On CPUs with VHE the loader stays at
	EL2 and doesn't set CNTVOFF_EL2, but the clock is the same: the kernel then
	runs at EL2 with HCR_EL2.E2H set, where reading CNTVCT_EL0 ignores the
	offset. Elsewhere the calls compile to nothing.
*/


#define BOOT_TIMELINE_SETTING	"boot_timeline"


#if defined(__aarch64__) && (!defined(_BOOT_MODE) \
	|| defined(_BOOT_PLATFORM_EFI))

#define BOOT_TIMELINE_SUPPORTED	1

/*!	Records the current time under \a name, which must be a string literal.
	A counter read and a store, without locking: call it from one thread.
	The loader and the kernel have room for 12 marks each (kMaxEntries in
	boot_timeline.cpp); further marks are dropped silently.
*/
void boot_timeline_mark(const char* name);

/*!	Prints the recorded milestones if the setting is on. Call it once. */
void boot_timeline_print(void);

#else

static inline void
boot_timeline_mark(const char*)
{
}


static inline void
boot_timeline_print(void)
{
}

#endif


#endif	// KERNEL_BOOT_BOOT_TIMELINE_H
