/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_S2IDLE_H
#define _KERNEL_S2IDLE_H


/*!	Suspend to idle (s2idle.cpp), for every architecture.

	A platform whose wake sources need a driver's help in the sleep (a
	power button that is a coprocessor's message) gives hooks; all are
	optional, and called by the sleeping thread with interrupts enabled
	(the other CPUs are disabled meanwhile), except sleep_pending().
	- sleep_can_wake(): whether something can end a sleep without a
	  timeout.
	- sleep_prepare(): first, when the sleep starts.
	- sleep_begin(): before the boot CPU starts to idle: the wake sources'
	  interrupts on. B_OK if one is armed.
	- sleep_pending(): with interrupts disabled, right before the boot CPU
	  waits: whether something came in that sleep_poll() has to look at.
	- sleep_poll(): after every wake-up of the boot CPU, and by the clock:
	  looks at what came in and reports a wake event with
	  device_manager_wakeup_event(). Returns when it wants the next look at
	  the latest (B_INFINITE_TIMEOUT: only after an interrupt).
	- sleep_end(): after the sleep.

	Based on air/OS's arm64 platform hooks (arch_platform_hooks.h).
*/


#include <SupportDefs.h>


typedef struct s2idle_platform_hooks {
	bool		(*sleep_can_wake)(void);
	void		(*sleep_prepare)(void);
	status_t	(*sleep_begin)(void);
	bool		(*sleep_pending)(void);
	bigtime_t	(*sleep_poll)(void);
	void		(*sleep_end)(void);
	const char*	name;
		// for the log
} s2idle_platform_hooks;


#ifdef __cplusplus
extern "C" {
#endif

void s2idle_init(void);

void s2idle_set_platform_hooks(const s2idle_platform_hooks* hooks);

/*!	A driver whose interrupt reports a wake event with
	device_manager_wakeup_event() (a power button, a lid, a keyboard) says
	so while it can: a sleep without a timeout is only allowed while
	something can end it.
*/
void s2idle_add_wake_source(void);
void s2idle_remove_wake_source(void);

/*!	Called by the interrupt dispatcher: counts the device interrupts in a
	sleep, for its statistics. */
void s2idle_note_interrupt(int32 vector);

#ifdef __cplusplus
}
#endif


#endif	/* _KERNEL_S2IDLE_H */
