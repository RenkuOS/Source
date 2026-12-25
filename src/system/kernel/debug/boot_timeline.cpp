/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Boot timeline, see <boot/boot_timeline.h>. Built for arm64 only, into the
	kernel and into the EFI boot loader.
*/


#include <boot/boot_timeline.h>

#include <KernelExport.h>

#include <safemode.h>


struct boot_timeline_entry {
	const char*	name;
	bigtime_t	time;
};

static const int32 kMaxEntries = 12;

static boot_timeline_entry sEntries[kMaxEntries];
static int32 sEntryCount;


static bigtime_t
boot_timeline_now(void)
{
#ifdef _BOOT_MODE
	// The kernel's system_time() is CNTVCT_EL0 in microseconds. Entered at
	// EL2, the loader sets CNTVOFF_EL2 to 0 before the kernel runs, so the
	// physical count read now is what the kernel's virtual count will be.
	// Entered at EL1, nothing changes the virtual count.
	uint64 el;
	uint64 ticks;
	uint64 frequency;
	asm volatile("mrs %0, CurrentEL" : "=r"(el));
	asm volatile("isb" : : : "memory");
	if ((el >> 2) == 2)
		asm volatile("mrs %0, cntpct_el0" : "=r"(ticks));
	else
		asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
	asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
	if (frequency == 0)
		return 0;

	return (ticks / frequency) * 1000000
		+ (ticks % frequency) * 1000000 / frequency;
#else
	return system_time();
#endif
}


void
boot_timeline_mark(const char* name)
{
	if (sEntryCount >= kMaxEntries)
		return;

	sEntries[sEntryCount].name = name;
	sEntries[sEntryCount].time = boot_timeline_now();
	sEntryCount++;
}


void
boot_timeline_print(void)
{
	if (!get_safemode_boolean(BOOT_TIMELINE_SETTING, false))
		return;

	for (int32 i = 0; i < sEntryCount; i++) {
		bigtime_t delta = i > 0 ? sEntries[i].time - sEntries[i - 1].time : 0;
		dprintf("boot_timeline: %s %" B_PRIdBIGTIME " us (+%" B_PRIdBIGTIME
			" us)\n", sEntries[i].name, sEntries[i].time, delta);
	}
}
