/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

// Checks that the TSC, system_time() and CLOCK_MONOTONIC don't go backwards
// within a thread or when threads on different CPUs read them in turn.
// Usage: x86_tsc_monotonicity_test [seconds] [threads]

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <OS.h>


static const int32 kMaxThreads = 64;

static bool sHasRDTSCP;
static int32 sTurn;
static int32 sThreadCount;
static int32 sStop;
static bool sHavePrevious;
static uint64 sPreviousTSC;
static bigtime_t sPreviousTime;
static int64 sPreviousMonotonic;
static uint32 sPreviousCPU;

static uint64 sReads;
static uint64 sCrossCPU;
static uint64 sTSCBackwards;
static uint64 sTimeBackwards;
static uint64 sMonotonicBackwards;


struct Worker {
	int32 index;
	uint64 reads;
	uint64 backwards;
};


static uint64
read_tsc(uint32* _cpu)
{
	uint32 low, high;
	if (sHasRDTSCP) {
		asm volatile("rdtscp" : "=a"(low), "=d"(high), "=c"(*_cpu)
			: : "memory");
	} else {
		*_cpu = 0xffffffff;
		// x86_64 always supports SSE2.
		asm volatile("mfence; lfence; rdtsc" : "=a"(low), "=d"(high)
			: : "memory");
	}
	return ((uint64)high << 32) | low;
}


static int64
monotonic_time()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64)ts.tv_sec * 1000000000 + ts.tv_nsec;
}


static status_t
worker(void* data)
{
	Worker* state = (Worker*)data;
	uint64 localTSC = 0;
	bigtime_t localTime = 0;
	int64 localMonotonic = 0;

	while (atomic_get(&sStop) == 0) {
		// Hand the turn to each thread in sequence, so that successive reads
		// come from different threads and usually different CPUs.
		while (atomic_get(&sTurn) != state->index) {
			if (atomic_get(&sStop) != 0)
				return B_OK;
			__asm__ __volatile__("pause");
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);

		uint32 cpu;
		uint64 tsc = read_tsc(&cpu);
		bigtime_t now = system_time();
		int64 monotonic = monotonic_time();

		if (sHavePrevious) {
			if (tsc < sPreviousTSC)
				sTSCBackwards++;
			if (now < sPreviousTime)
				sTimeBackwards++;
			if (monotonic < sPreviousMonotonic)
				sMonotonicBackwards++;
			if (sHasRDTSCP && cpu != sPreviousCPU)
				sCrossCPU++;
		}
		sHavePrevious = true;
		sPreviousTSC = tsc;
		sPreviousTime = now;
		sPreviousMonotonic = monotonic;
		sPreviousCPU = cpu;
		sReads++;

		if (state->reads > 0) {
			if (tsc < localTSC || now < localTime || monotonic < localMonotonic)
				state->backwards++;
		}
		localTSC = tsc;
		localTime = now;
		localMonotonic = monotonic;
		state->reads++;

		int32 next = state->index + 1;
		if (next == sThreadCount)
			next = 0;
		atomic_set(&sTurn, next);
	}
	return B_OK;
}


static int
parse_positive(const char* text, int maximum)
{
	char* end;
	errno = 0;
	long value = strtol(text, &end, 10);
	if (errno != 0 || end == text || *end != '\0' || value <= 0
		|| value > maximum) {
		return 0;
	}
	return (int)value;
}


int
main(int argc, char** argv)
{
	system_info info;
	get_system_info(&info);
	int seconds = argc > 1 ? parse_positive(argv[1], 3600) : 5;
	int count = argc > 2 ? parse_positive(argv[2], kMaxThreads)
		: (info.cpu_count < kMaxThreads ? (int)info.cpu_count : kMaxThreads);
	if (argc > 3 || seconds == 0 || count == 0) {
		fprintf(stderr, "usage: %s [seconds (1-3600)] [threads (1-64)]\n",
			argv[0]);
		return 2;
	}

	uint32 a, b, c, d;
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
		: "a"(0x80000000), "c"(0));
	if (a >= 0x80000001) {
		asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			: "a"(0x80000001), "c"(0));
		sHasRDTSCP = (d & (1U << 27)) != 0;
	}

	Worker states[kMaxThreads] = {};
	sThreadCount = count;
	thread_id threads[kMaxThreads];
	int started = 0;
	bool failed = false;
	for (; started < count; started++) {
		states[started].index = started;
		threads[started] = spawn_thread(worker, "tsc test", B_NORMAL_PRIORITY,
			&states[started]);
		if (threads[started] < 0) {
			fprintf(stderr, "Could not create test thread %d\n", started);
			failed = true;
			break;
		}
		status_t status = resume_thread(threads[started]);
		if (status != B_OK) {
			fprintf(stderr, "Could not start test thread %d\n", started);
			kill_thread(threads[started]);
			failed = true;
			break;
		}
	}

	snooze((bigtime_t)seconds * 1000000);
	atomic_set(&sStop, 1);

	uint64 threadBackwards = 0;
	for (int i = 0; i < started; i++) {
		status_t status;
		while (wait_for_thread(threads[i], &status) == B_INTERRUPTED) {
		}
		threadBackwards += states[i].backwards;
	}

	printf("x86_tsc_monotonicity_test: %" B_PRIu32 " CPUs, %d threads, %d s, %s\n",
		info.cpu_count, started, seconds, sHasRDTSCP ? "RDTSCP" : "RDTSC");
	printf("TSC: %" B_PRIu64 " reads, %" B_PRIu64
		" cross-CPU transitions, %" B_PRIu64 " backward steps\n",
		sReads, sCrossCPU, sTSCBackwards);
	printf("system_time(): %" B_PRIu64 " backward steps\n", sTimeBackwards);
	printf("CLOCK_MONOTONIC: %" B_PRIu64 " backward steps\n",
		sMonotonicBackwards);
	printf("per-thread backward steps: %" B_PRIu64 "\n", threadBackwards);

	if (sReads == 0 || sTSCBackwards != 0 || sTimeBackwards != 0
		|| sMonotonicBackwards != 0 || threadBackwards != 0) {
		failed = true;
	}
	if (sHasRDTSCP && info.cpu_count > 1 && count > 1 && sCrossCPU == 0) {
		fprintf(stderr, "No transitions between CPUs were observed\n");
		failed = true;
	}

	printf("x86_tsc_monotonicity_test: %s\n", failed ? "FAILED" : "PASSED");
	return failed ? 1 : 0;
}
