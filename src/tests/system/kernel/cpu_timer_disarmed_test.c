/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	cpu_timer_disarmed_test: checks that CPU-time timers that are not armed
	read as disarmed (POSIX getitimer() and timer_gettime(): it_value is zero
	for a disarmed timer and for a one-shot timer that has expired), and that
	an armed one is not reported as disarmed while no thread of the team runs.

	- getitimer(ITIMER_VIRTUAL/ITIMER_PROF) and timer_gettime() of a new
	  process or thread CPU-time timer give zero;
	- writing what getitimer() returned back with setitimer(), as stress-ng's
	  syscall stressor does, raises no SIGVTALRM or SIGPROF;
	- a one-shot process or thread CPU-time timer reads zero once it expired;
	- setitimer() returns the old value of an armed ITIMER_PROF while the
	  only thread sleeps.

	usage: cpu_timer_disarmed_test
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>


static int sFailures;
static volatile sig_atomic_t sSignals;


static void
check(int ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
count_signal(int signal)
{
	sSignals++;
}


static int
itimerval_is_zero(const struct itimerval* value)
{
	return value->it_value.tv_sec == 0 && value->it_value.tv_usec == 0
		&& value->it_interval.tv_sec == 0 && value->it_interval.tv_usec == 0;
}


static int
itimerspec_is_zero(const struct itimerspec* value)
{
	return value->it_value.tv_sec == 0 && value->it_value.tv_nsec == 0
		&& value->it_interval.tv_sec == 0 && value->it_interval.tv_nsec == 0;
}


static void
burn_cpu(long milliseconds)
{
	struct timespec start, now;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start);
	do {
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
	} while ((now.tv_sec - start.tv_sec) * 1000
		+ (now.tv_nsec - start.tv_nsec) / 1000000 < milliseconds);
}


static void
test_itimer_fresh_and_round_trip(void)
{
	static const int kWhich[2] = { ITIMER_VIRTUAL, ITIMER_PROF };
	static const char* kName[2] = { "ITIMER_VIRTUAL", "ITIMER_PROF" };
	char what[128];
	long i;
	int t;

	for (t = 0; t < 2; t++) {
		struct itimerval value;
		int ok = getitimer(kWhich[t], &value) == 0
			&& itimerval_is_zero(&value);
		snprintf(what, sizeof(what), "getitimer(%s) of a new process is zero",
			kName[t]);
		check(ok, what);
	}

	sSignals = 0;
	for (i = 0; i < 100000; i++) {
		struct itimerval value, old;
		getitimer(kWhich[i % 2], &value);
		setitimer(kWhich[i % 2], &value, &old);
	}
	burn_cpu(50);
	check(sSignals == 0,
		"getitimer()/setitimer() round trips raise no SIGVTALRM/SIGPROF");
}


static void
test_timer_create(clockid_t clock, const char* name)
{
	struct sigevent event;
	struct itimerspec value;
	timer_t timer;
	char what[128];

	memset(&event, 0, sizeof(event));
	event.sigev_notify = SIGEV_NONE;
	if (timer_create(clock, &event, &timer) != 0) {
		snprintf(what, sizeof(what), "timer_create(%s): %s", name,
			strerror(errno));
		check(0, what);
		return;
	}

	snprintf(what, sizeof(what), "timer_gettime() of a new %s timer is zero",
		name);
	check(timer_gettime(timer, &value) == 0 && itimerspec_is_zero(&value),
		what);

	memset(&value, 0, sizeof(value));
	value.it_value.tv_nsec = 1000000;
	timer_settime(timer, 0, &value, NULL);
	burn_cpu(50);
	snprintf(what, sizeof(what),
		"timer_gettime() of an expired one-shot %s timer is zero", name);
	check(timer_gettime(timer, &value) == 0 && itimerspec_is_zero(&value),
		what);

	timer_delete(timer);
}


static void
test_old_value_while_sleeping(void)
{
	struct itimerval value, old;

	memset(&value, 0, sizeof(value));
	value.it_value.tv_sec = 100;
	setitimer(ITIMER_PROF, &value, NULL);
	usleep(100000);

	memset(&value, 0, sizeof(value));
	setitimer(ITIMER_PROF, &value, &old);
	check(old.it_value.tv_sec > 0 || old.it_value.tv_usec > 0,
		"setitimer() returns the armed ITIMER_PROF while the thread sleeps");
}


int
main(void)
{
	signal(SIGVTALRM, count_signal);
	signal(SIGPROF, count_signal);

	test_itimer_fresh_and_round_trip();
	test_timer_create(CLOCK_PROCESS_CPUTIME_ID, "CLOCK_PROCESS_CPUTIME_ID");
	test_timer_create(CLOCK_THREAD_CPUTIME_ID, "CLOCK_THREAD_CPUTIME_ID");
	test_old_value_while_sleeping();

	check(sSignals == 0, "no SIGVTALRM/SIGPROF at all");
	printf("%s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
