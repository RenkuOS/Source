/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A signal whose action is to ignore it must not interrupt a blocking
	syscall (Haiku ticket #20226), while caught signals still do, and
	sigwait() and sigsuspend() still return for default-ignored signals.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>


static int sFailures = 0;
static volatile sig_atomic_t sCaught = 0;


static void
caught(int signal)
{
	sCaught = signal;
}


static long
elapsed_ms(const struct timeval* start)
{
	struct timeval now;
	gettimeofday(&now, NULL);
	return (now.tv_sec - start->tv_sec) * 1000
		+ (now.tv_usec - start->tv_usec) / 1000;
}


static void
check(const char* name, int ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		sFailures++;
}


/*!	Has a child send \a signal (or exit if \a signal is SIGCHLD) after 300 ms
	while the parent blocks in select() for up to \a seconds.
	Returns the select() result, sets \a _error and \a _ms.
*/
static int
select_while_signalled(int signal, int seconds, int* _error, long* _ms)
{
	pid_t parent = getpid();
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		exit(2);
	}
	if (child == 0) {
		usleep(300000);
		if (signal != SIGCHLD)
			kill(parent, signal);
		_exit(0);
	}

	struct timeval start;
	struct timeval timeout = { seconds, 0 };
	gettimeofday(&start, NULL);
	errno = 0;
	int result = select(0, NULL, NULL, NULL, &timeout);
	*_error = errno;
	*_ms = elapsed_ms(&start);

	if (waitpid(child, NULL, 0) != child) {
		perror("waitpid");
		sFailures++;
	}
	return result;
}


int
main()
{
	int error;
	long ms;
	int result;

	// SIGCHLD with its default action (the ticket's case)
	result = select_while_signalled(SIGCHLD, 2, &error, &ms);
	printf("  SIGCHLD default: select %d, errno %d, %ld ms\n", result, error,
		ms);
	check("SIGCHLD with SIG_DFL does not interrupt select()",
		result == 0 && ms >= 1900);

	// SIGWINCH with its default action
	result = select_while_signalled(SIGWINCH, 2, &error, &ms);
	printf("  SIGWINCH default: select %d, errno %d, %ld ms\n", result, error,
		ms);
	check("SIGWINCH with SIG_DFL does not interrupt select()",
		result == 0 && ms >= 1900);

	// SIGUSR1 explicitly ignored
	signal(SIGUSR1, SIG_IGN);
	result = select_while_signalled(SIGUSR1, 2, &error, &ms);
	printf("  SIGUSR1 ignored: select %d, errno %d, %ld ms\n", result, error,
		ms);
	check("SIGUSR1 with SIG_IGN does not interrupt select()",
		result == 0 && ms >= 1900);

	// A caught SIGCHLD still interrupts
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = caught;
	sigaction(SIGCHLD, &action, NULL);
	sCaught = 0;
	result = select_while_signalled(SIGCHLD, 5, &error, &ms);
	printf("  SIGCHLD caught: select %d, errno %d, %ld ms\n", result, error,
		ms);
	check("caught SIGCHLD interrupts select() with EINTR",
		result == -1 && error == EINTR && ms < 4000 && sCaught == SIGCHLD);

	// A caught SIGUSR1 still interrupts
	sigaction(SIGUSR1, &action, NULL);
	sCaught = 0;
	result = select_while_signalled(SIGUSR1, 5, &error, &ms);
	printf("  SIGUSR1 caught: select %d, errno %d, %ld ms\n", result, error,
		ms);
	check("caught SIGUSR1 interrupts select() with EINTR",
		result == -1 && error == EINTR && ms < 4000 && sCaught == SIGUSR1);

	// sigwait() for a blocked, default-ignored SIGCHLD
	signal(SIGCHLD, SIG_DFL);
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigprocmask(SIG_BLOCK, &set, NULL);
	pid_t child = fork();
	if (child == 0) {
		usleep(300000);
		_exit(0);
	}
	struct timeval start;
	gettimeofday(&start, NULL);
	int received = 0;
	result = sigwait(&set, &received);
	ms = elapsed_ms(&start);
	printf("  sigwait: %d, signal %d, %ld ms\n", result, received, ms);
	check("sigwait() returns a default-ignored SIGCHLD",
		result == 0 && received == SIGCHLD && ms < 4000);
	waitpid(child, NULL, 0);

	// sigsuspend() returns for a caught SIGCHLD that was blocked before
	sigaction(SIGCHLD, &action, NULL);
	sCaught = 0;
	child = fork();
	if (child == 0) {
		usleep(300000);
		_exit(0);
	}
	sigset_t empty;
	sigemptyset(&empty);
	gettimeofday(&start, NULL);
	result = sigsuspend(&empty);
	ms = elapsed_ms(&start);
	printf("  sigsuspend: %d, errno %d, caught %d, %ld ms\n", result, errno,
		(int)sCaught, ms);
	check("sigsuspend() returns for SIGCHLD",
		result == -1 && sCaught == SIGCHLD && ms < 4000);
	waitpid(child, NULL, 0);
	sigprocmask(SIG_UNBLOCK, &set, NULL);
	signal(SIGCHLD, SIG_DFL);

	// waitpid() still waits for the child, with SIGCHLD at SIG_DFL
	child = fork();
	if (child == 0) {
		usleep(300000);
		_exit(7);
	}
	int status = 0;
	result = waitpid(child, &status, 0);
	check("waitpid() reaps the child",
		result == child && WIFEXITED(status) && WEXITSTATUS(status) == 7);

	printf("%d failures\n", sFailures);
	return sFailures != 0;
}
