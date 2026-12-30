/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	exec() of the main thread and of another thread, with arguments, the
	environment and a path near the size limit, and a failed exec(), after
	which the caller must go on unharmed.

	The kernel copies the path and the arguments in a function of their own
	and loads the program after it returned (to keep its stack shallow);
	this checks that everything still arrives.

	Prints one PASS or FAIL line; the exit status is 0 if it passed.
*/


#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* kShell = "/bin/sh";
static int sFailures = 0;


static void
check(int ok, const char* what)
{
	if (!ok) {
		printf("FAIL: %s\n", what);
		sFailures++;
	}
}


/*!	Forks, runs \a child in the child, returns the child's exit status or
	-1 if it didn't exit normally.
*/
static int
run_child(void (*child)(void*), void* cookie)
{
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		child(cookie);
		_exit(99);
	}

	int status;
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}


static void
exec_shell(void* cookie)
{
	const char* script = (const char*)cookie;
	char* const argv[] = { (char*)"sh", (char*)"-c", (char*)script, NULL };
	char* const envp[] = { (char*)"EXEC_ARGS_TEST=value 1", NULL };
	execve(kShell, argv, envp);
	_exit(98);
}


static void
exec_long_path(void* /*cookie*/)
{
	// "/bin/sh" reached through as many "/./" as fit into PATH_MAX
	char path[PATH_MAX];
	size_t length = 0;
	while (length + 2 + strlen(kShell) + 1 <= sizeof(path)) {
		memcpy(path + length, "/.", 2);
		length += 2;
	}
	strcpy(path + length, kShell);
	char* const argv[] = { (char*)"sh", (char*)"-c", (char*)"exit 5", NULL };
	execv(path, argv);
	_exit(98);
}


static void
exec_failures(void* /*cookie*/)
{
	char* const argv[] = { (char*)"x", NULL };

	errno = 0;
	if (execv("/nonexistent/exec_args_test", argv) != -1 || errno != ENOENT)
		_exit(1);

	// the process must still work after the failed exec() calls
	char buffer[64];
	snprintf(buffer, sizeof(buffer), "pid %d", (int)getpid());
	if (strlen(buffer) < 5)
		_exit(3);

	_exit(0);
}


static void*
thread_exec(void* cookie)
{
	exec_shell(cookie);
	return NULL;
}


static void
exec_from_thread(void* cookie)
{
	pthread_t thread;
	if (pthread_create(&thread, NULL, thread_exec, cookie) != 0)
		_exit(97);
	pthread_join(thread, NULL);
	_exit(96);
}


int
main()
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	check(run_child(exec_shell, (void*)"exit 7") == 7,
		"exec of the main thread");
	check(run_child(exec_shell,
			(void*)"test \"$EXEC_ARGS_TEST\" = \"value 1\" && exit 8") == 8,
		"environment passed to the new program");
	check(run_child(exec_shell,
			(void*)"set -- a 'b c' d; test $# = 3 && test \"$2\" = 'b c' "
				"&& exit 4") == 4,
		"arguments passed to the new program");
	check(run_child(exec_long_path, NULL) == 5,
		"exec of a path of PATH_MAX - 1 characters");
	check(run_child(exec_failures, NULL) == 0,
		"a failed exec() returns ENOENT, the caller goes on");
	check(run_child(exec_from_thread, (void*)"exit 9") == 9,
		"exec from a thread that isn't the main thread");

	// many in a row, for leaks or a growing stack showing up as failures
	int i;
	for (i = 0; i < 200; i++) {
		if (run_child(exec_shell, (void*)"exit 3") != 3)
			break;
	}
	check(i == 200, "200 exec() calls in a row");

	if (sFailures == 0)
		printf("PASS: exec() with arguments, environment, long path, "
			"failure and from a thread\n");
	return sFailures == 0 ? 0 : 1;
}
