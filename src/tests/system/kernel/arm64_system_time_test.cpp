/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests arm64 system_time(), which converts counter ticks with a multiply
	and shift instead of a division:
	- the conversion (arm64_system_time.h) at common counter frequencies
	  equals floor(ticks * 1000000 / frequency) for up to 300 years of ticks,
	  and the fraction is rounded up;
	- the factors the kernel published in the commpage are those for this
	  machine's CNTFRQ_EL0;
	- system_time() lies between the old division formula applied to counter
	  reads taken just before and just after it;
	- system_time() never goes backwards, per thread and across all CPUs,
	  with threads pinned to each CPU and while they migrate.
	Exits 0 when every check passes.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <arm64_system_time.h>
#include <commpage_defs.h>
#include <real_time_data.h>


extern "C" const void* __gCommPageAddress;
extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static int32 sFailures;
static int32 sCPUCount;
static int64 sMaxTime;
static volatile bool sStop;


#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			if (atomic_add(&sFailures, 1) < 20) { \
				printf("FAILED %s:%d: ", __FILE__, __LINE__); \
				printf(__VA_ARGS__); \
				printf("\n"); \
			} \
		} \
	} while (false)


static inline uint64
read_counter()
{
	uint64 value;
	asm volatile("isb; mrs %0, cntvct_el0" : "=r" (value) : : "memory");
	return value;
}


static inline uint64
read_frequency()
{
	uint64 value;
	asm volatile("mrs %0, cntfrq_el0" : "=r" (value));
	return value;
}


//! The formula system_time() used before, exact and overflow free.
static inline uint64
old_system_time(uint64 ticks, uint64 frequency)
{
	return (ticks / frequency) * 1000000
		+ (ticks % frequency) * 1000000 / frequency;
}


static void
check_frequency(uint64 frequency)
{
	arm64_system_time_conversion conversion;
	arm64_init_system_time_conversion(frequency, &conversion);

	typedef unsigned __int128 uint128;
	uint64 remainder = 1000000 % frequency;
	uint128 scale = (uint128)1 << (64 + conversion.shift);
	uint128 ceilFraction = ((uint128)remainder * scale + frequency - 1)
		/ frequency;
	CHECK(conversion.integer == 1000000 / frequency
			&& conversion.fraction == (uint64)ceilFraction
			&& ceilFraction >> 64 == 0,
		"%" B_PRIu64 " Hz: integer %" B_PRIu64 " fraction %#" B_PRIx64
		" shift %" B_PRIu32, frequency, conversion.integer,
		conversion.fraction, conversion.shift);
	if (frequency > 1000000) {
		CHECK(conversion.fraction >> 63 == 1,
			"%" B_PRIu64 " Hz: fraction %#" B_PRIx64 " doesn't use 64 bits",
			frequency, conversion.fraction);
	}

	// Ticks whose exact time is a whole microsecond, and those just before:
	// the latter are where a too small or too large fraction shows first.
	uint64 step = frequency;
	for (uint64 a = 1000000, b = frequency; b != 0;) {
		uint64 t = a % b;
		a = b;
		b = t;
		if (b == 0)
			step = frequency / a;
	}
	uint64 maxTicks = (uint64)(300 * 365.25 * 86400) * frequency;
	uint64 random = 0x9e3779b97f4a7c15ULL ^ frequency;
	for (int i = 0; i < 1000000; i++) {
		random ^= random << 13;
		random ^= random >> 7;
		random ^= random << 17;
		uint64 ticks;
		switch (i % 4) {
			case 0:
				ticks = random % maxTicks;
				break;
			case 1:
				ticks = random % (maxTicks / step) * step;
				break;
			case 2:
				ticks = random % (maxTicks / step) * step + step - 1;
				break;
			default:
				ticks = maxTicks - 1 - random % (maxTicks / 100);
				break;
		}
		if (i < 4096)
			ticks = i;

		uint64 expected = (uint64)((uint128)ticks * 1000000 / frequency);
		uint64 got = arm64_ticks_to_system_time(ticks, &conversion);
		CHECK(got == expected, "%" B_PRIu64 " Hz, ticks %" B_PRIu64 ": %"
			B_PRIu64 " instead of %" B_PRIu64, frequency, ticks, got, expected);
		CHECK(arm64_ticks_to_system_time(ticks + 1, &conversion) >= got,
			"%" B_PRIu64 " Hz, ticks %" B_PRIu64 ": not monotonic", frequency,
			ticks);
	}
}


static void
check_commpage_factors(uint64 frequency)
{
	const addr_t* table = (const addr_t*)__gCommPageAddress;
	const real_time_data* data = (const real_time_data*)
		((addr_t)__gCommPageAddress + table[COMMPAGE_ENTRY_REAL_TIME_DATA]);
	const arm64_system_time_conversion& published
		= data->arch_data.system_time_conversion;

	arm64_system_time_conversion expected;
	arm64_init_system_time_conversion(frequency, &expected);
	printf("CNTFRQ %" B_PRIu64 " Hz: integer %" B_PRIu64 " fraction %#"
		B_PRIx64 " shift %" B_PRIu32 " erratum %" B_PRIu32 "\n", frequency,
		published.integer, published.fraction, published.shift,
		published.counter_erratum);
	CHECK(published.integer == expected.integer
			&& published.fraction == expected.fraction
			&& published.shift == expected.shift,
		"the commpage factors are not those for CNTFRQ");
}


static void
check_against_counter(uint64 frequency)
{
	for (int i = 0; i < 10000000; i++) {
		uint64 before = read_counter();
		bigtime_t time = system_time();
		uint64 after = read_counter();
		CHECK((uint64)time >= old_system_time(before, frequency)
				&& (uint64)time <= old_system_time(after, frequency),
			"system_time() %" B_PRId64 " outside [%" B_PRIu64 ", %" B_PRIu64
			"]", time, old_system_time(before, frequency),
			old_system_time(after, frequency));
	}
}


static void
pin_to_cpu(int32 cpu)
{
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	mask[cpu / 32] |= 1u << (cpu % 32);
	_kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask));
}


static status_t
monotonic_thread(void* data)
{
	int32 cpu = (int32)(addr_t)data;
	bool migrate = cpu >= sCPUCount;
	cpu %= sCPUCount;
	pin_to_cpu(cpu);

	bigtime_t last = 0;
	for (uint64 i = 0; !sStop; i++) {
		if (migrate && i % 1000 == 0) {
			cpu = (cpu + 1) % sCPUCount;
			pin_to_cpu(cpu);
		}

		int64 max = atomic_get64(&sMaxTime);
		bigtime_t time = system_time();
		CHECK(time >= last, "thread went back from %" B_PRId64 " to %"
			B_PRId64, last, time);
		CHECK(time >= max, "CPU %" B_PRId32 " read %" B_PRId64 " after %"
			B_PRId64 " was read", cpu, time, max);
		last = time;
		while (max < time) {
			int64 previous = atomic_test_and_set64(&sMaxTime, time, max);
			if (previous == max)
				break;
			max = previous;
		}
	}
	return B_OK;
}


static void
check_monotonic(bigtime_t duration)
{
	system_info info;
	get_system_info(&info);
	sCPUCount = info.cpu_count;

	// One thread pinned to each CPU, and as many that move to the next CPU
	// every 1000 reads.
	thread_id threads[2 * 64];
	int32 count = min_c(2 * sCPUCount, (int32)B_COUNT_OF(threads));
	sStop = false;
	for (int32 i = 0; i < count; i++) {
		threads[i] = spawn_thread(monotonic_thread, "system_time reader",
			B_NORMAL_PRIORITY, (void*)(addr_t)i);
		resume_thread(threads[i]);
	}
	snooze(duration);
	sStop = true;
	for (int32 i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}
	printf("monotonic: %" B_PRId32 " threads on %" B_PRId32 " CPUs for %"
		B_PRId64 " ms\n", count, sCPUCount, duration / 1000);
}


int
main(int argc, char** argv)
{
	bigtime_t duration = argc > 1 ? atoll(argv[1]) * 1000000 : 10000000;
	uint64 frequency = read_frequency();

	static const uint64 kFrequencies[] = { 32768, 1000000, 19200000,
		24000000, 25000000, 50000000, 54000000, 62500000, 100000000,
		1000000000 };
	for (size_t i = 0; i < B_COUNT_OF(kFrequencies); i++)
		check_frequency(kFrequencies[i]);
	check_frequency(frequency);

	check_commpage_factors(frequency);
	check_against_counter(frequency);
	check_monotonic(duration);

	printf("arm64_system_time_test: %s (%" B_PRId32 " failures)\n",
		sFailures == 0 ? "PASSED" : "FAILED", sFailures);
	return sFailures == 0 ? 0 : 1;
}
