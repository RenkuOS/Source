/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	sync_signal_order_test: a fault's own signal is delivered before other
	pending signals.

	When an instruction faults, the signal it raises (SIGSEGV, SIGBUS, SIGILL,
	SIGFPE, SIGTRAP, SIGSYS) has to reach its handler before any other signal
	that happens to be pending at that moment, as on Linux: otherwise the
	other handler runs first, and the fault's handler runs later, after
	unrelated code. Here a periodic timer sends SIGRTMIN every 100 us while
	the thread faults in a loop; the SIGRTMIN handler blocks the fault's
	signal and asks sigpending() whether it waits behind it. It never may.

	- SIGSEGV from a read of a PROT_NONE page, left with siglongjmp();
	- on x86_64, SIGTRAP from int3. On 32-bit x86 the kernel sends int3 to the
	  debugger even if the program handles SIGTRAP.

	usage: sync_signal_order_test
*/


#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>


#define FAULTS	20000


static int sFailures;
static int sFaultSignal;
static sigjmp_buf sJump;
static volatile long sFaults, sTicks, sOvertaken;


static void
check(int ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
on_tick(int signal)
{
	sigset_t pending;
	sigpending(&pending);
	sTicks++;
	if (sigismember(&pending, sFaultSignal))
		sOvertaken++;
}


static void
on_segv(int signal)
{
	sFaults++;
	siglongjmp(sJump, 1);
}


#if defined(__x86_64__)
static void
on_trap(int signal)
{
	sFaults++;
}
#endif


static int
start_ticks(int faultSignal, timer_t* timer)
{
	struct sigaction action;
	struct sigevent event;
	struct itimerspec value;

	sFaultSignal = faultSignal;
	sFaults = sTicks = sOvertaken = 0;

	memset(&action, 0, sizeof(action));
	action.sa_handler = on_tick;
	sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, faultSignal);
	sigaction(SIGRTMIN, &action, NULL);

	memset(&event, 0, sizeof(event));
	event.sigev_notify = SIGEV_SIGNAL;
	event.sigev_signo = SIGRTMIN;
	if (timer_create(CLOCK_MONOTONIC, &event, timer) != 0)
		return -1;

	memset(&value, 0, sizeof(value));
	value.it_value.tv_nsec = 100000;
	value.it_interval.tv_nsec = 100000;
	return timer_settime(*timer, 0, &value, NULL);
}


static void
report(timer_t timer, const char* name)
{
	char what[160];

	timer_delete(timer);
	signal(SIGRTMIN, SIG_IGN);
	printf("%s: %ld faults, %ld ticks, %ld ticks with the fault's signal "
		"pending\n", name, sFaults, sTicks, sOvertaken);
	snprintf(what, sizeof(what),
		"%s is delivered before a pending SIGRTMIN", name);
	check(sFaults == FAULTS && sOvertaken == 0, what);
}


static void
test_segv(void)
{
	struct sigaction action;
	timer_t timer;
	size_t pageSize = (size_t)sysconf(_SC_PAGESIZE);
	volatile int* page = (volatile int*)mmap(NULL, pageSize, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		check(0, "mmap() of a PROT_NONE page");
		return;
	}

	memset(&action, 0, sizeof(action));
	action.sa_handler = on_segv;
	sigaction(SIGSEGV, &action, NULL);

	if (start_ticks(SIGSEGV, &timer) != 0) {
		check(0, "timer_create()/timer_settime()");
		return;
	}

	while (sFaults < FAULTS) {
		if (sigsetjmp(sJump, 1) == 0)
			(void)*page;
	}

	report(timer, "SIGSEGV");
	signal(SIGSEGV, SIG_DFL);
	munmap((void*)page, pageSize);
}


#if defined(__x86_64__)
static void
test_trap(void)
{
	struct sigaction action;
	timer_t timer;

	memset(&action, 0, sizeof(action));
	action.sa_handler = on_trap;
	sigaction(SIGTRAP, &action, NULL);

	if (start_ticks(SIGTRAP, &timer) != 0) {
		check(0, "timer_create()/timer_settime()");
		return;
	}

	while (sFaults < FAULTS)
		__asm__ volatile("int3");

	report(timer, "SIGTRAP");
	signal(SIGTRAP, SIG_DFL);
}
#endif


int
main(void)
{
	test_segv();
#if defined(__x86_64__)
	test_trap();
#endif

	printf("%s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
