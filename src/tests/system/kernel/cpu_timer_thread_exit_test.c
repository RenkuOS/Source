/*
 * Copyright 2026, Kevin Adams, kevinadams05@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	cpu_timer_thread_exit_test: lets threads exit while a CPU-time timer of
	their team is armed and other threads of the team are running.

	thread_exit() used to update the team's timers without the team's
	time_lock, while the scheduler did the same on another CPU. That broke the
	timer list of a CPU. On such a kernel this test panics the system, although
	not in every run. It needs at least two CPUs.

	Each round is a child process that arms ITIMER_PROF, starts a few short
	threads, and then ends with _exit() or exec() while they still run.

	usage: cpu_timer_thread_exit_test [ <rounds> ]
*/


#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <SupportDefs.h>


#define THREAD_COUNT	6


static void
burn_time(long microseconds)
{
	struct timeval start, now;
	gettimeofday(&start, NULL);
	do {
		gettimeofday(&now, NULL);
	} while ((now.tv_sec - start.tv_sec) * 1000000L
		+ (now.tv_usec - start.tv_usec) < microseconds);
}


static void*
short_thread(void* data)
{
	burn_time((long)(addr_t)data);
	return NULL;
}


static void
run_child(int round)
{
	struct itimerval value;
	pthread_t thread;
	int i;

	/* ignored signals stay ignored after exec() */
	signal(SIGPROF, SIG_IGN);

	value.it_interval.tv_sec = value.it_value.tv_sec = 0;
	value.it_interval.tv_usec = value.it_value.tv_usec = 1000;
	if (setitimer(ITIMER_PROF, &value, NULL) != 0)
		_exit(2);

	for (i = 0; i < THREAD_COUNT; i++) {
		if (pthread_create(&thread, NULL, &short_thread,
				(void*)(addr_t)(1000 + i * 2000)) != 0) {
			_exit(3);
		}
		pthread_detach(thread);
	}

	burn_time(8000);

	if (round % 2 != 0) {
		execl("/bin/true", "true", (char*)NULL);
		_exit(4);
	}
	_exit(0);
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 2000;
	int failed = 0;
	int i;

	for (i = 0; i < rounds; i++) {
		int status = -1;
		pid_t child = fork();
		if (child < 0) {
			perror("fork");
			return 1;
		}
		if (child == 0)
			run_child(i);

		if (waitpid(child, &status, 0) != child || status != 0) {
			if (failed++ == 0)
				printf("round %d: child ended with status %#x\n", i, status);
		}
	}

	printf("%s: %d rounds, %d failed\n", failed == 0 ? "PASS" : "FAIL",
		rounds, failed);
	return failed == 0 ? 0 : 1;
}
