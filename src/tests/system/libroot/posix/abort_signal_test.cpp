/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	abort() must terminate the process with SIGABRT even when a SIGABRT
	handler returns, SIGABRT is blocked, or it is ignored (POSIX abort()).
	Each case runs in a child; the parent checks how the child ended and how
	often its handler was called (the handler writes a byte to a pipe).
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static int sHandlerPipe = -1;


static void
returning_handler(int)
{
	write(sHandlerPipe, "h", 1);
}


static void
resetting_handler(int)
{
	// as stress-ng's sigabrt stressor does
	write(sHandlerPipe, "h", 1);
	signal(SIGABRT, SIG_DFL);
}


static void
set_handler(void (*handler)(int))
{
	struct sigaction action = {};
	action.sa_handler = handler;
	sigemptyset(&action.sa_mask);
	sigaction(SIGABRT, &action, NULL);
}


static void
setup_returning()
{
	set_handler(returning_handler);
}


static void
setup_resetting()
{
	set_handler(resetting_handler);
}


static void
setup_ignored()
{
	set_handler(SIG_IGN);
}


static void
setup_blocked()
{
	set_handler(returning_handler);
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGABRT);
	sigprocmask(SIG_BLOCK, &set, NULL);
}


static bool
run_case(const char* name, void (*setup)(), int expectedCalls)
{
	int pipeFDs[2];
	if (pipe(pipeFDs) != 0) {
		printf("FAIL %s: pipe failed\n", name);
		return false;
	}

	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL %s: fork failed\n", name);
		return false;
	}
	if (child == 0) {
		close(pipeFDs[0]);
		sHandlerPipe = pipeFDs[1];
		setup();
		abort();
		_exit(42);
	}
	close(pipeFDs[1]);

	int status;
	if (waitpid(child, &status, 0) != child) {
		printf("FAIL %s: waitpid failed\n", name);
		close(pipeFDs[0]);
		return false;
	}

	char buffer[16];
	ssize_t calls = read(pipeFDs[0], buffer, sizeof(buffer));
	close(pipeFDs[0]);
	if (calls < 0)
		calls = 0;

	bool ok = true;
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
		ok = false;
		if (WIFEXITED(status)) {
			printf("FAIL %s: exited normally with status %d\n", name,
				WEXITSTATUS(status));
		} else if (WIFSIGNALED(status)) {
			printf("FAIL %s: terminated by signal %d (%s)\n", name,
				WTERMSIG(status), strsignal(WTERMSIG(status)));
		} else
			printf("FAIL %s: status %#x\n", name, status);
	}
	if (calls != expectedCalls) {
		ok = false;
		printf("FAIL %s: handler called %zd times, expected %d\n", name,
			calls, expectedCalls);
	}
	if (ok) {
		printf("PASS %s: terminated by SIGABRT, handler called %zd times\n",
			name, calls);
	}
	return ok;
}


int
main()
{
	int failed = 0;
	failed += !run_case("handler that returns", setup_returning, 1);
	failed += !run_case("handler that restores SIG_DFL", setup_resetting, 1);
	failed += !run_case("SIGABRT blocked, handler installed", setup_blocked,
		1);
	failed += !run_case("SIGABRT ignored", setup_ignored, 0);

	printf("%d failed\n", failed);
	return failed != 0;
}
