/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A signal whose action is to ignore it is not made pending when it is
	sent, unless somebody can still consume it: a thread that blocks it or
	waits in sigwait(), or a debugger. Checks that, and what must keep working
	around it: sigwait() and friends, a later change of the action, SIGCHLD
	with SIG_IGN, SIGCONT, SIGSTOP and SIGKILL.

	With "--raise-ignored" the program only raises two ignored signals and
	exits; that is for running it under strace, which must still show them.
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


static int sFailures = 0;
static volatile sig_atomic_t sCaught = 0;
static volatile sig_atomic_t sCaughtCount = 0;


static void
caught(int signal)
{
	sCaught = signal;
	sCaughtCount++;
}


static void
check(const char* name, int ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!ok)
		sFailures++;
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
set_handler(int signal, void (*handler)(int))
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handler;
	sigaction(signal, &action, NULL);
}


static void
set_blocked(int signal, bool blocked)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, signal);
	pthread_sigmask(blocked ? SIG_BLOCK : SIG_UNBLOCK, &set, NULL);
}


static bool
is_pending(int signal)
{
	sigset_t set;
	sigemptyset(&set);
	sigpending(&set);
	return sigismember(&set, signal) == 1;
}


// #pragma mark - an ignored signal sent at any time does not interrupt


static volatile bool sStop;
static volatile long sSelectCalls;
static volatile long sSelectInterrupted;
static volatile long sSelectOther;


static void*
select_loop(void*)
{
	while (!sStop) {
		struct timeval timeout = { 0, 1000 };
		int result = select(0, NULL, NULL, NULL, &timeout);
		if (result < 0 && errno == EINTR)
			sSelectInterrupted++;
		else if (result != 0)
			sSelectOther++;
		sSelectCalls++;
	}
	return NULL;
}


/*!	A thread calls select() with a timeout of 1 ms in a loop, while this
	thread sends it (\a toThread) or the team an ignored signal as fast as it
	can for \a seconds. Many of the signals arrive while the other thread is
	in the kernel and has not blocked yet.
*/
static void
test_signal_storm(const char* name, int signal, bool toThread, int seconds)
{
	sStop = false;
	sSelectCalls = sSelectInterrupted = sSelectOther = 0;

	pthread_t thread;
	if (pthread_create(&thread, NULL, select_loop, NULL) != 0) {
		check("pthread_create", 0);
		return;
	}

	struct timeval start;
	gettimeofday(&start, NULL);
	long sent = 0;
	while (elapsed_ms(&start) < seconds * 1000) {
		for (int i = 0; i < 100; i++) {
			if (toThread)
				pthread_kill(thread, signal);
			else
				kill(getpid(), signal);
			sent++;
		}
	}

	sStop = true;
	pthread_join(thread, NULL);

	printf("  %s: %ld signals sent, %ld select() calls, %ld EINTR, "
		"%ld other results\n", name, sent, (long)sSelectCalls,
		(long)sSelectInterrupted, (long)sSelectOther);
	check(name, sSelectCalls > 0 && sSelectInterrupted == 0
		&& sSelectOther == 0);
}


// #pragma mark - sigwait() and friends


static void
test_sigwait()
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);

	signal(SIGUSR1, SIG_IGN);
	set_blocked(SIGUSR1, true);

	// sent to the team before the wait
	kill(getpid(), SIGUSR1);
	check("an ignored, blocked signal sent to the team is pending",
		is_pending(SIGUSR1));
	siginfo_t info;
	memset(&info, 0, sizeof(info));
	struct timespec timeout = { 2, 0 };
	int result = sigtimedwait(&set, &info, &timeout);
	check("sigtimedwait() returns an ignored signal sent before",
		result == SIGUSR1 && info.si_signo == SIGUSR1);

	// sent to the thread before the wait
	raise(SIGUSR1);
	check("an ignored, blocked signal sent to the thread is pending",
		is_pending(SIGUSR1));
	int received = 0;
	result = sigwait(&set, &received);
	check("sigwait() returns an ignored signal sent before",
		result == 0 && received == SIGUSR1);

	// sent, with a value, while waiting
	pid_t parent = getpid();
	pid_t child = fork();
	if (child == 0) {
		usleep(300000);
		union sigval value;
		value.sival_int = 42;
		sigqueue(parent, SIGUSR1, value);
		_exit(0);
	}
	memset(&info, 0, sizeof(info));
	struct timeval start;
	gettimeofday(&start, NULL);
	alarm(20);
	result = sigwaitinfo(&set, &info);
	alarm(0);
	long ms = elapsed_ms(&start);
	printf("  sigwaitinfo: %d, value %d, %ld ms\n", result,
		info.si_value.sival_int, ms);
	check("sigwaitinfo() returns an ignored signal sent while waiting",
		result == SIGUSR1 && info.si_value.sival_int == 42);
	waitpid(child, NULL, 0);

	// nothing is left, and a timed wait runs into its timeout
	check("nothing is pending afterwards", !is_pending(SIGUSR1));
	timeout.tv_sec = 0;
	timeout.tv_nsec = 200000000;
	errno = 0;
	result = sigtimedwait(&set, &info, &timeout);
	check("sigtimedwait() times out with EAGAIN",
		result == -1 && errno == EAGAIN);

	set_blocked(SIGUSR1, false);
	signal(SIGUSR1, SIG_DFL);
}


// #pragma mark - change of the action


static int sPipe[2];
static volatile sig_atomic_t sReaderCaught;


static void*
pipe_reader(void*)
{
	char c;
	ssize_t bytes = read(sPipe[0], &c, 1);
	// a few trips into the kernel and back, so that a pending signal would
	// be delivered
	for (int i = 0; i < 10; i++)
		getpid();
	sReaderCaught = sCaughtCount;
	return (void*)(bytes == 1 ? (void*)1 : NULL);
}


static void
test_action_change()
{
	// Sent while ignored and not blocked, to a thread that sleeps in the
	// kernel: the signal is gone, a handler installed later does not get it.
	signal(SIGUSR2, SIG_IGN);
	sCaughtCount = 0;
	if (pipe(sPipe) != 0) {
		check("pipe", 0);
		return;
	}
	pthread_t thread;
	pthread_create(&thread, NULL, pipe_reader, NULL);
	usleep(300000);
	pthread_kill(thread, SIGUSR2);
	usleep(100000);
	set_handler(SIGUSR2, caught);
	write(sPipe[1], "x", 1);
	void* result;
	pthread_join(thread, &result);
	printf("  handler calls after the reader returned: %d\n",
		(int)sReaderCaught);
	check("a signal sent while ignored is not delivered to a later handler",
		result != NULL && sCaughtCount == 0);
	close(sPipe[0]);
	close(sPipe[1]);

	// the handler itself works
	raise(SIGUSR2);
	check("the handler gets a signal sent after it was installed",
		sCaughtCount == 1);

	// Sent while ignored and blocked: it stays pending and is delivered
	// when a handler is installed and the signal unblocked.
	signal(SIGUSR2, SIG_IGN);
	set_blocked(SIGUSR2, true);
	sCaughtCount = 0;
	kill(getpid(), SIGUSR2);
	check("a signal sent while ignored and blocked is pending",
		is_pending(SIGUSR2));
	set_handler(SIGUSR2, caught);
	check("it is still pending with a handler installed",
		is_pending(SIGUSR2) && sCaughtCount == 0);
	set_blocked(SIGUSR2, false);
	check("it is delivered once when unblocked", sCaughtCount == 1);

	// Pending and blocked with a handler, then ignored: discarded.
	set_blocked(SIGUSR2, true);
	sCaughtCount = 0;
	kill(getpid(), SIGUSR2);
	bool wasPending = is_pending(SIGUSR2);
	signal(SIGUSR2, SIG_IGN);
	bool stillPending = is_pending(SIGUSR2);
	set_handler(SIGUSR2, caught);
	set_blocked(SIGUSR2, false);
	check("setting the action to SIG_IGN discards a pending signal",
		wasPending && !stillPending && sCaughtCount == 0);

	signal(SIGUSR2, SIG_DFL);
}


// #pragma mark - SIGCHLD with SIG_IGN


static void
test_sigchld_ignored()
{
	signal(SIGCHLD, SIG_IGN);

	pid_t child = fork();
	if (child == 0) {
		usleep(300000);
		_exit(3);
	}

	struct timeval start;
	struct timeval timeout = { 1, 0 };
	gettimeofday(&start, NULL);
	errno = 0;
	int result = select(0, NULL, NULL, NULL, &timeout);
	long ms = elapsed_ms(&start);
	printf("  select: %d, errno %d, %ld ms\n", result, errno, ms);
	check("SIGCHLD with SIG_IGN does not interrupt select()",
		result == 0 && ms >= 900);

	// The child has exited by now. Whether its status can still be
	// collected is not what is tested here (it can, at the time of writing);
	// the call must not block or be interrupted.
	int status = 0;
	errno = 0;
	alarm(20);
	pid_t waited = waitpid(child, &status, 0);
	alarm(0);
	printf("  waitpid(child): %s, errno %d, status %#x\n",
		waited == child ? "the child" : waited == -1 ? "-1" : "other", errno,
		status);
	check("waitpid() for the exited child returns it or fails with ECHILD",
		(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 3)
			|| (waited == -1 && errno == ECHILD));

	// waitpid() waits for the children to exit, then fails
	child = fork();
	if (child == 0) {
		usleep(500000);
		_exit(0);
	}
	gettimeofday(&start, NULL);
	errno = 0;
	alarm(20);
	waited = waitpid(-1, &status, 0);
	alarm(0);
	ms = elapsed_ms(&start);
	printf("  waitpid(-1): %d, errno %d, %ld ms\n", (int)waited, errno, ms);
	check("waitpid(-1) waits for the child and fails with ECHILD",
		waited == -1 && errno == ECHILD && ms >= 400);

	// the child is gone, not a zombie
	bool gone = false;
	for (int i = 0; i < 50 && !gone; i++) {
		gone = kill(child, 0) == -1 && errno == ESRCH;
		if (!gone)
			usleep(100000);
	}
	check("the child does not stay around", gone);

	signal(SIGCHLD, SIG_DFL);
}


// #pragma mark - SIGCONT, SIGSTOP, SIGKILL


/*!	Reads from \a fd for up to \a ms milliseconds, returns the number of bytes
	that arrived.
*/
static int
bytes_within(int fd, int ms)
{
	int total = 0;
	struct timeval start;
	gettimeofday(&start, NULL);
	while (true) {
		long left = ms - elapsed_ms(&start);
		if (left <= 0)
			break;
		fd_set set;
		FD_ZERO(&set);
		FD_SET(fd, &set);
		struct timeval timeout = { left / 1000, (left % 1000) * 1000 };
		if (select(fd + 1, &set, NULL, NULL, &timeout) <= 0)
			continue;
		char buffer[64];
		ssize_t bytes = read(fd, buffer, sizeof(buffer));
		if (bytes <= 0)
			break;
		total += bytes;
	}
	return total;
}


static void
test_stop_continue(bool ignoreContinue)
{
	int fds[2];
	if (pipe(fds) != 0) {
		check("pipe", 0);
		return;
	}

	pid_t child = fork();
	if (child == 0) {
		close(fds[0]);
		if (ignoreContinue)
			signal(SIGCONT, SIG_IGN);
		// SIGSTOP and SIGKILL cannot be ignored
		errno = 0;
		char first = 'r';
		if (signal(SIGSTOP, SIG_IGN) != SIG_ERR
			|| signal(SIGKILL, SIG_IGN) != SIG_ERR) {
			first = 'E';
		}
		write(fds[1], &first, 1);
		while (true) {
			usleep(20000);
			write(fds[1], ".", 1);
		}
	}
	close(fds[1]);

	char first = 0;
	read(fds[0], &first, 1);
	check("SIGSTOP and SIGKILL cannot be set to SIG_IGN", first == 'r');

	kill(child, SIGSTOP);
	int status = 0;
	alarm(20);
	pid_t waited = waitpid(child, &status, WUNTRACED);
	alarm(0);
	check("SIGSTOP stops the child",
		waited == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);

	bytes_within(fds[0], 300);
		// what was written before the stop
	int whileStopped = bytes_within(fds[0], 500);
	check("the stopped child does not run", whileStopped == 0);

	kill(child, SIGCONT);
	int afterContinue = bytes_within(fds[0], 3000);
	printf("  SIGCONT %s: %d bytes while stopped, %d after SIGCONT\n",
		ignoreContinue ? "ignored" : "default", whileStopped, afterContinue);
	check(ignoreContinue
			? "an ignored SIGCONT continues the stopped child"
			: "SIGCONT continues the stopped child",
		afterContinue > 0);

	// stop again and kill while stopped
	kill(child, SIGSTOP);
	alarm(20);
	waited = waitpid(child, &status, WUNTRACED);
	while (waited == child && !WIFSTOPPED(status)) {
		// with SIGCONT at its default action the continuation may be
		// reported first
		waited = waitpid(child, &status, WUNTRACED);
	}
	alarm(0);
	check("SIGSTOP stops the child again",
		waited == child && WIFSTOPPED(status));

	kill(child, SIGKILL);
	alarm(20);
	waited = waitpid(child, &status, 0);
	alarm(0);
	check("SIGKILL ends the stopped child",
		waited == child && WIFSIGNALED(status)
			&& WTERMSIG(status) == SIGKILL);

	close(fds[0]);
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--raise-ignored") == 0) {
		signal(SIGUSR1, SIG_IGN);
		raise(SIGUSR1);
		kill(getpid(), SIGWINCH);
			// ignored by default
		puts("raised");
		return 0;
	}

	signal(SIGUSR1, SIG_IGN);
	test_signal_storm("SIGUSR1 with SIG_IGN sent to the thread never "
		"interrupts select()", SIGUSR1, true, 3);
	test_signal_storm("SIGUSR1 with SIG_IGN sent to the team never "
		"interrupts select()", SIGUSR1, false, 3);
	signal(SIGUSR1, SIG_DFL);
	test_signal_storm("SIGWINCH with SIG_DFL sent to the thread never "
		"interrupts select()", SIGWINCH, true, 3);
	test_signal_storm("SIGURG with SIG_DFL sent to the team never "
		"interrupts select()", SIGURG, false, 3);

	test_sigwait();
	test_action_change();
	test_sigchld_ignored();
	test_stop_continue(true);
	test_stop_continue(false);

	printf("%d failures\n", sFailures);
	return sFailures != 0;
}
