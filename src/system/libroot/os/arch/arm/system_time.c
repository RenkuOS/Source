/*
 * Copyright 2012-2026, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		François Revol <revol@free.fr>
 */

#include <OS.h>

#include <syscalls.h>


bigtime_t
system_time(void)
{
	// Not every ARMv7 core has the generic timer (Cortex-A9 does not), so
	// there is no counter userland could read directly; ask the kernel.
	return _kern_system_time();
}
