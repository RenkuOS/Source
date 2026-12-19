/*
 * Copyright 2019-2026 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <OS.h>

#include <arch_cpu.h>
#include <arm64_system_time.h>
#include <libroot_private.h>


struct arm64_system_time_conversion __arm64_system_time_conversion;


bigtime_t
system_time(void)
{
	// Loaded before the barrier, so the loads overlap it.
	const struct arm64_system_time_conversion conversion
		= __arm64_system_time_conversion;
	uint64 ticks;

	// Prevent reordering which could cause time to jump back.
	arm64_isb();
	ticks = arm64_read_counter(conversion.counter_erratum != 0);

	return arm64_ticks_to_system_time(ticks, &conversion);
}
