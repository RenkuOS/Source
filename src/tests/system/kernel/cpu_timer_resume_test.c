/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	cpu_timer_resume_test: CPU-time timers keep running after their thread
	was descheduled.

	A thread or process CPU-time timer counts only while the thread (or a
	thread of the team) runs. When the thread is descheduled the kernel
	timer behind it is stopped, and it must be started again when the
	thread runs again. Each check arms a timer, sleeps a moment so the
	thread is descheduled before the timer is due, then burns CPU time and
	expects the signal within a second of wall time:

	- a one-shot CLOCK_THREAD_CPUTIME_ID timer;
	- a periodic CLOCK_THREAD_CPUTIME_ID timer, over 50 sleeps;
	- the same two for CLOCK_PROCESS_CPUTIME_ID;
	- a one-shot and a periodic ITIMER_VIRTUAL (the team's user CPU time),
	  which is checked when a thread stops running rather than timed;
	- a thread CPU-time timer that is deleted while armed, after a sleep,
	  by a thread that then exits.

	usage: cpu_timer_resume_test
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>


static int sFailures;
static volatile sig_atomic_t sTicks;


static void
check(int ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
count_tick(int signal)
{
	sTicks++;
}


static long long
wall_microseconds(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000000LL + now.tv_nsec / 1000;
}


/*!	Spins until sTicks differs from \a before, at most one second of wall
	time. Returns whether a tick came.
*/
static int
spin_for_tick(sig_atomic_t before)
{
	long long start = wall_microseconds();
	while (sTicks == before && wall_microseconds() - start < 1000000)
		;
	return sTicks != before;
}


static int
create_timer(clockid_t clock, timer_t* timer)
{
	struct sigevent event;
	memset(&event, 0, sizeof(event));
	event.sigev_notify = SIGEV_SIGNAL;
	event.sigev_signo = SIGUSR1;
	return timer_create(clock, &event, timer);
}


static void
arm(timer_t timer, long nanoseconds, long interval)
{
	struct itimerspec value;
	memset(&value, 0, sizeof(value));
	value.it_value.tv_nsec = nanoseconds;
	value.it_interval.tv_nsec = interval;
	timer_settime(timer, 0, &value, NULL);
}


static void
test_clock(clockid_t clock, const char* name)
{
	char what[128];
	timer_t timer;
	int round, missed;

	if (create_timer(clock, &timer) != 0) {
		snprintf(what, sizeof(what), "timer_create(%s): %s", name,
			strerror(errno));
		check(0, what);
		return;
	}

	// one-shot: armed, then the thread sleeps before it is due
	sTicks = 0;
	arm(timer, 5000000, 0);
	usleep(20000);
	snprintf(what, sizeof(what),
		"one-shot %s timer fires after the thread slept", name);
	check(spin_for_tick(0), what);

	// periodic: the thread sleeps between ticks
	missed = 0;
	arm(timer, 2000000, 2000000);
	for (round = 0; round < 50; round++) {
		sig_atomic_t before = sTicks;
		usleep(1000);
		if (!spin_for_tick(before))
			missed++;
	}
	arm(timer, 0, 0);
	snprintf(what, sizeof(what),
		"periodic %s timer ticks after each sleep (%d of 50 missed)", name,
		missed);
	check(missed == 0, what);

	timer_delete(timer);
}


static void
test_itimer_virtual(void)
{
	struct itimerval value;
	char what[128];
	int round, missed;

	sTicks = 0;
	memset(&value, 0, sizeof(value));
	value.it_value.tv_usec = 5000;
	setitimer(ITIMER_VIRTUAL, &value, NULL);
	usleep(20000);
	check(spin_for_tick(0), "one-shot ITIMER_VIRTUAL fires after the thread "
		"slept");

	missed = 0;
	value.it_value.tv_usec = 2000;
	value.it_interval.tv_usec = 2000;
	setitimer(ITIMER_VIRTUAL, &value, NULL);
	for (round = 0; round < 50; round++) {
		sig_atomic_t before = sTicks;
		usleep(1000);
		if (!spin_for_tick(before))
			missed++;
	}
	memset(&value, 0, sizeof(value));
	setitimer(ITIMER_VIRTUAL, &value, NULL);
	snprintf(what, sizeof(what),
		"periodic ITIMER_VIRTUAL ticks after each sleep (%d of 50 missed)",
		missed);
	check(missed == 0, what);
}


static void*
delete_armed_timer(void* data)
{
	timer_t timer;
	if (create_timer(CLOCK_THREAD_CPUTIME_ID, &timer) != 0)
		return (void*)1;
	arm(timer, 500000000, 0);
	usleep(10000);
	timer_delete(timer);
	return NULL;
}


static void
test_delete_while_armed(void)
{
	pthread_t thread;
	void* result = (void*)1;
	int i, ok = 1;

	for (i = 0; i < 20 && ok; i++) {
		if (pthread_create(&thread, NULL, delete_armed_timer, NULL) != 0
			|| pthread_join(thread, &result) != 0 || result != NULL)
			ok = 0;
	}
	check(ok, "thread CPU-time timers deleted while armed, then thread exits");
}


int
main(void)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = count_tick;
	sigaction(SIGUSR1, &action, NULL);
	sigaction(SIGVTALRM, &action, NULL);

	test_clock(CLOCK_THREAD_CPUTIME_ID, "CLOCK_THREAD_CPUTIME_ID");
	test_clock(CLOCK_PROCESS_CPUTIME_ID, "CLOCK_PROCESS_CPUTIME_ID");
	test_itimer_virtual();
	test_delete_while_armed();

	printf("%s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
