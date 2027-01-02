/*
 * Copyright 2027, Andrea Bernardi. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	ppoll() and pselect() replace the signal mask only while they run. The
	original mask must be back when they return, also when a signal handler
	was called, and the handler must run with the temporary mask plus the
	signals its sigaction asks to block.
*/


#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>


enum call_type {
	PPOLL,
	PSELECT
};

static const char* const kCallNames[] = { "ppoll", "pselect" };

static int sFailures = 0;
static int sPipe[2];
static pthread_t sMainThread;

static volatile sig_atomic_t sUsr1Count = 0;
static volatile sig_atomic_t sUsr2Count = 0;
static sigset_t sHandlerMask;
static sigset_t sContextMask;


static void
check(const char* call, const char* what, bool ok)
{
	printf("%-4s %s: %s\n", ok ? "ok" : "FAIL", call, what);
	if (!ok)
		sFailures++;
}


static void
usr1_handler(int signal, siginfo_t* info, void* context)
{
	sUsr1Count++;
	pthread_sigmask(SIG_BLOCK, NULL, &sHandlerMask);
	sContextMask = ((ucontext_t*)context)->uc_sigmask;
}


static void
usr2_handler(int signal)
{
	sUsr2Count++;
}


static int
call(call_type type, const struct timespec* timeout, const sigset_t* mask)
{
	errno = 0;

	if (type == PPOLL) {
		struct pollfd fd = { sPipe[0], POLLIN, 0 };
		return ppoll(&fd, 1, timeout, mask);
	}

	fd_set set;
	FD_ZERO(&set);
	FD_SET(sPipe[0], &set);
	return pselect(sPipe[0] + 1, &set, NULL, NULL, timeout, mask);
}


/*!	Sets the mask all tests start with: SIGUSR1, SIGUSR2 and SIGHUP blocked.
*/
static void
reset()
{
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGUSR2);
	sigaddset(&mask, SIGHUP);
	pthread_sigmask(SIG_SETMASK, &mask, NULL);

	sUsr1Count = 0;
	sUsr2Count = 0;
}


static bool
original_mask_is_set()
{
	sigset_t mask;
	pthread_sigmask(SIG_BLOCK, NULL, &mask);
	return sigismember(&mask, SIGUSR1) == 1 && sigismember(&mask, SIGUSR2) == 1
		&& sigismember(&mask, SIGHUP) == 1 && sigismember(&mask, SIGTERM) == 0
		&& sigismember(&mask, SIGWINCH) == 0;
}


static void*
send_signal(void*)
{
	usleep(50000);
	pthread_kill(sMainThread, SIGUSR1);
	return NULL;
}


static void
test(call_type type)
{
	const char* name = kCallNames[type];
	const struct timespec zero = { 0, 0 };
	const struct timespec shortTime = { 0, 20000000 };

	// the temporary mask: only SIGTERM is blocked
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGTERM);

	// no signal
	reset();
	int result = call(type, &shortTime, &mask);
	check(name, "no signal: times out", result == 0);
	check(name, "no signal: mask restored", original_mask_is_set());

	// a pending signal
	reset();
	raise(SIGUSR1);
	check(name, "pending signal: blocked before the call", sUsr1Count == 0);
	result = call(type, &zero, &mask);
	check(name, "pending signal: interrupts", result == -1 && errno == EINTR);
	check(name, "pending signal: handler called once", sUsr1Count == 1);
	check(name, "pending signal: mask restored", original_mask_is_set());
	check(name, "pending signal: handler runs with the temporary mask",
		sigismember(&sHandlerMask, SIGTERM) == 1
			&& sigismember(&sHandlerMask, SIGUSR2) == 0
			&& sigismember(&sHandlerMask, SIGHUP) == 0);
	check(name, "pending signal: handler blocks its signal and sa_mask",
		sigismember(&sHandlerMask, SIGUSR1) == 1
			&& sigismember(&sHandlerMask, SIGWINCH) == 1);
	check(name, "pending signal: context has the original mask",
		sigismember(&sContextMask, SIGUSR1) == 1
			&& sigismember(&sContextMask, SIGUSR2) == 1
			&& sigismember(&sContextMask, SIGTERM) == 0);
	raise(SIGUSR1);
	check(name, "pending signal: blocked again after the call",
		sUsr1Count == 1);
	result = call(type, &zero, &mask);
	check(name, "pending signal: a second call gets the next one",
		result == -1 && errno == EINTR && sUsr1Count == 2);

	// two pending signals
	reset();
	raise(SIGUSR1);
	raise(SIGUSR2);
	result = call(type, &zero, &mask);
	check(name, "two signals: interrupts", result == -1 && errno == EINTR);
	check(name, "two signals: mask restored", original_mask_is_set());
	check(name, "two signals: both handlers called",
		sUsr1Count == 1 && sUsr2Count == 1);

	// a signal while waiting
	reset();
	pthread_t thread;
	pthread_create(&thread, NULL, &send_signal, NULL);
	result = call(type, NULL, &mask);
	check(name, "signal while waiting: interrupts",
		result == -1 && errno == EINTR && sUsr1Count == 1);
	check(name, "signal while waiting: mask restored", original_mask_is_set());
	pthread_join(thread, NULL);

	// a pending signal that is ignored
	reset();
	signal(SIGHUP, SIG_DFL);
	raise(SIGHUP);
	signal(SIGHUP, SIG_IGN);
	call(type, &shortTime, &mask);
	check(name, "ignored signal: mask restored", original_mask_is_set());

	// a pending signal that is ignored by default: there is no handler to
	// call, but the way out of the kernel is still the one for signals
	reset();
	sigset_t childMask;
	sigemptyset(&childMask);
	sigaddset(&childMask, SIGCHLD);
	pthread_sigmask(SIG_BLOCK, &childMask, NULL);
	raise(SIGCHLD);
	result = call(type, &zero, &mask);
	check(name, "default-ignored signal: no error but EINTR",
		result == 0 || (result == -1 && errno == EINTR));
	pthread_sigmask(SIG_BLOCK, NULL, &childMask);
	check(name, "default-ignored signal: mask restored",
		original_mask_is_set() && sigismember(&childMask, SIGCHLD) == 1);

	// a pending signal and something to read
	reset();
	write(sPipe[1], "x", 1);
	raise(SIGUSR1);
	call(type, &zero, &mask);
	check(name, "signal and data: mask restored", original_mask_is_set());
	char buffer;
	read(sPipe[0], &buffer, 1);

	// many times
	reset();
	bool ok = true;
	for (int i = 0; i < 10000 && ok; i++) {
		raise(SIGUSR1);
		ok = sUsr1Count == i && call(type, &zero, &mask) == -1
			&& sUsr1Count == i + 1;
	}
	check(name, "10000 times", ok && original_mask_is_set());
}


int
main()
{
	sMainThread = pthread_self();
	if (pipe(sPipe) != 0) {
		perror("pipe");
		return 1;
	}

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = &usr1_handler;
	action.sa_flags = SA_SIGINFO;
	sigaddset(&action.sa_mask, SIGWINCH);
	sigaction(SIGUSR1, &action, NULL);
	signal(SIGUSR2, &usr2_handler);

	test(PPOLL);
	test(PSELECT);

	printf("%d failures\n", sFailures);
	return sFailures != 0 ? 1 : 0;
}
