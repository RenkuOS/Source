/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that mprotect() makes a page coherent for instruction fetch before
	another CPU can execute it.

	The arm64 kernel has to make a page's new code visible to instruction
	fetch before the page table entry allows execution
	(VMSAv8TranslationMap::Protect()); done the other way around, another CPU
	can run its stale instruction cache lines through the already executable
	entry.

	Each round, a prober thread on CPU 1 runs the page's old code, so its
	instruction cache holds it. The main thread on CPU 0 makes the page
	writable, stores new code without any cache maintenance and makes it
	executable again. While that mprotect() runs, the prober calls the page
	once at a random moment. The call may fault (the page isn't executable
	yet) or return the new value; the old value means stale instructions ran.
	The old order showed this in 1-3 % of the rounds on a Cortex-A72 and on
	Apple cores (QEMU HVF), so the default run catches it many times over.

	protect_exec_race_test [rounds]
*/


#include <OS.h>

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const size_t kPageSize = B_PAGE_SIZE;
static const int kDefaultRounds = 50000;
static const bigtime_t kTimeLimit = 25000000;
	// stop early on slow machines (emulators)

static uint32_t* sCode;
static uint32 sMaxDelay;
	// spin iterations: covers before, during and after the mprotect()

// Handshake between the threads; written by one, polled by the other.
static volatile int32 sStep = -1;
	// main thread: 2 * round = run the old code, 2 * round + 1 = probe,
	// -2 = quit
static volatile int32 sWarmed = -1;
	// prober: the old code of this round has run
static volatile int32 sProbed = -1;
	// prober: the probe of this round is done
static volatile uint32 sDelay;

// Written by the prober only, read by the main thread after the join.
static int64 sStale;
static int64 sNew;
static int64 sFaults;
static int64 sOther;
static int64 sWarmFailures;

static sigjmp_buf sJump;
	// used by the prober thread only


static void
on_signal(int)
{
	siglongjmp(sJump, 1);
}


static bool
pin_to(int32 cpu)
{
	uint32 mask[64];
		// more than any CPUSet: the kernel takes its size from the front
	memset(mask, 0, sizeof(mask));
	mask[cpu / 32] |= 1u << (cpu % 32);
	return _kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask))
		== B_OK;
}


//! Fills the page with "movz w0, #value; ret", so any line returns \a value.
static void
write_code(uint32_t value)
{
	for (size_t i = 0; i < kPageSize / sizeof(uint32_t); i += 2) {
		sCode[i] = 0x52800000 | ((value & 0xffff) << 5);
		sCode[i + 1] = 0xd65f03c0;
	}
}


static int
call_code()
{
	return ((int (*)())sCode)();
}


static void
spin(uint32 count)
{
	for (volatile uint32 i = 0; i < count; i++)
		;
}


static uint32_t
old_value(int round)
{
	return (2 * round) & 0xffff;
}


static uint32_t
new_value(int round)
{
	return (2 * round + 1) & 0xffff;
}


static void*
prober(void*)
{
	if (!pin_to(1))
		fprintf(stderr, "could not pin the prober to CPU 1\n");

	struct sigaction action = {};
	action.sa_handler = on_signal;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);

	for (int round = 0; ; round++) {
		while (sStep != 2 * round && sStep != -2)
			;
		if (sStep == -2)
			break;

		// The main thread made the old code coherent: fill our instruction
		// cache with it.
		int value = 0;
		for (int i = 0; i < 8; i++)
			value = call_code();
		if ((uint32_t)value != old_value(round))
			sWarmFailures++;
		__atomic_store_n(&sWarmed, round, __ATOMIC_RELEASE);

		while (sStep != 2 * round + 1)
			;
		spin(sDelay);
		volatile int result = 0;
		volatile bool faulted = false;
		if (sigsetjmp(sJump, 1) == 0)
			result = call_code();
		else
			faulted = true;

		if (faulted)
			sFaults++;
		else if ((uint32_t)result == old_value(round))
			sStale++;
		else if ((uint32_t)result == new_value(round))
			sNew++;
		else
			sOther++;
		__atomic_store_n(&sProbed, round, __ATOMIC_RELEASE);
	}
	return NULL;
}


//! Sets sMaxDelay to about three mprotect() calls worth of spinning.
static void
calibrate()
{
	write_code(0);
	bigtime_t start = system_time();
	for (int i = 0; i < 1000; i++) {
		mprotect(sCode, kPageSize, PROT_READ | PROT_WRITE);
		mprotect(sCode, kPageSize, PROT_READ | PROT_EXEC);
	}
	bigtime_t perProtect = (system_time() - start) / 2000;

	const uint32 kSpins = 10000000;
	start = system_time();
	spin(kSpins);
	bigtime_t perSpins = system_time() - start;

	sMaxDelay = (uint32)((perProtect + 1) * kSpins * 3 / (perSpins + 1)) + 1;
	printf("mprotect() takes ~%lld us, probe delay 0-%" B_PRIu32 " spins\n",
		(long long)perProtect, sMaxDelay);
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : kDefaultRounds;
	if (rounds <= 0) {
		fprintf(stderr, "usage: %s [rounds]\n", argv[0]);
		return 2;
	}

	system_info info;
	get_system_info(&info);
	if (info.cpu_count < 2) {
		printf("protect_exec_race_test: needs 2 CPUs, skipped\n");
		return 0;
	}

	sCode = (uint32_t*)mmap(NULL, kPageSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sCode == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	if (!pin_to(0))
		fprintf(stderr, "could not pin the main thread to CPU 0\n");

	calibrate();

	pthread_t thread;
	if (pthread_create(&thread, NULL, prober, NULL) != 0) {
		fprintf(stderr, "pthread_create failed\n");
		return 2;
	}

	srand(1);
	bigtime_t deadline = system_time() + kTimeLimit;
	int round = 0;
	for (; round < rounds && system_time() < deadline; round++) {
		// old code, made coherent, run by the prober
		mprotect(sCode, kPageSize, PROT_READ | PROT_WRITE);
		write_code(old_value(round));
		mprotect(sCode, kPageSize, PROT_READ | PROT_EXEC);
		__atomic_store_n(&sStep, 2 * round, __ATOMIC_RELEASE);
		while (sWarmed != round)
			;

		// new code, made executable while the prober calls it
		mprotect(sCode, kPageSize, PROT_READ | PROT_WRITE);
		write_code(new_value(round));
		sDelay = (uint32)rand() % sMaxDelay;
		__atomic_store_n(&sStep, 2 * round + 1, __ATOMIC_RELEASE);
		spin(sMaxDelay / 3);
		mprotect(sCode, kPageSize, PROT_READ | PROT_EXEC);
		while (sProbed != round)
			;
	}
	__atomic_store_n(&sStep, -2, __ATOMIC_RELEASE);
	pthread_join(thread, NULL);

	printf("%d rounds: %lld stale, %lld new, %lld faulted, %lld other, "
		"%lld warm-up failures\n", round, (long long)sStale, (long long)sNew,
		(long long)sFaults, (long long)sOther, (long long)sWarmFailures);
	if (sStale != 0 || sOther != 0 || sWarmFailures != 0) {
		printf("FAIL: stale or unexpected code ran\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
