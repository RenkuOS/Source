/*
 * Copyright 2026, Renku OS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A process that calls disable_debugger(1) and then executes int3 must
	die from SIGTRAP instead of hanging. A process with its own SIGTRAP
	handler must still get the signal.
*/


#include <debugger.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static int sFailures;


static volatile sig_atomic_t sCaughtTrap;


static void
debugtrap(void)
{
	/* GCC 15 on this toolchain does not provide __builtin_debugtrap();
	   int3 is the instruction that builtin emits. */
#if defined(__has_builtin)
#	if __has_builtin(__builtin_debugtrap)
	__builtin_debugtrap();
	return;
#	endif
#endif
	__asm__ volatile("int3");
}


static void
trap_handler(int signal)
{
	(void)signal;
	sCaughtTrap = 1;
	_exit(42);
}


static int
wait_child(pid_t child, int timeoutSeconds, int* _status)
{
	int i;
	for (i = 0; i < timeoutSeconds * 10; i++) {
		pid_t waited = waitpid(child, _status, WNOHANG);
		if (waited == child)
			return 0;
		if (waited < 0)
			return -1;
		usleep(100000);
	}
	kill(child, SIGKILL);
	waitpid(child, _status, 0);
	return 1;
}


static void
test_disable_debugger_dies(void)
{
	pid_t child;
	int status = 0;
	int waited;
	child = fork();
	if (child < 0) {
		perror("fork");
		sFailures++;
		return;
	}
	if (child == 0) {
		disable_debugger(1);
		debugtrap();
		_exit(99);
	}

	waited = wait_child(child, 3, &status);
	if (waited != 0) {
		fprintf(stderr, "FAIL: child hung after disable_debugger(1) + int3\n");
		sFailures++;
		return;
	}
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTRAP) {
		fprintf(stderr, "FAIL: child status %#x, expected death by SIGTRAP\n",
			status);
		sFailures++;
		return;
	}
	printf("  disable_debugger(1) + int3: died from SIGTRAP\n");
}


static void
test_handler_still_runs(void)
{
	struct sigaction action;
	pid_t child;
	int status = 0;
	int waited;
	child = fork();
	if (child < 0) {
		perror("fork");
		sFailures++;
		return;
	}
	if (child == 0) {
		disable_debugger(1);
		memset(&action, 0, sizeof(action));
		action.sa_handler = trap_handler;
		sigemptyset(&action.sa_mask);
		if (sigaction(SIGTRAP, &action, NULL) != 0)
			_exit(98);
		debugtrap();
		_exit(sCaughtTrap ? 42 : 97);
	}

	waited = wait_child(child, 3, &status);
	if (waited != 0) {
		fprintf(stderr, "FAIL: child hung with a SIGTRAP handler\n");
		sFailures++;
		return;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) {
		fprintf(stderr, "FAIL: handler child status %#x, expected exit 42\n",
			status);
		sFailures++;
		return;
	}
	printf("  SIGTRAP handler after disable_debugger(1): ok\n");
}


int
main(void)
{
	test_disable_debugger_dies();
	test_handler_still_runs();

	if (sFailures != 0) {
		printf("int3_disable_debugger_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("int3_disable_debugger_test: all tests passed\n");
	return 0;
}
