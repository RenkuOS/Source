/*
 * Copyright 2026, Thomas Lindell.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	POSIX: while SIGCHLD is ignored or SA_NOCLDWAIT is set, children leave
	no wait status; wait() waits for all of them to die and then fails with
	ECHILD. That must also hold for children that were already dead when
	wait() was called.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const int kChildren = 5;
static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAILED", what);
	if (!ok)
		sFailures++;
}


/*!	Forks kChildren children and returns when all of them have exited. */
static bool
fork_children_and_let_them_die()
{
	int fds[2];
	if (pipe(fds) != 0)
		return false;

	for (int i = 0; i < kChildren; i++) {
		pid_t child = fork();
		if (child < 0)
			return false;
		if (child == 0)
			_exit(0);
	}

	// the children have closed their copies of the write end when read()
	// returns the end of file
	close(fds[1]);
	char buffer;
	while (read(fds[0], &buffer, 1) < 0 && errno == EINTR) {
	}
	close(fds[0]);

	// give them the time to finish dying
	usleep(500000);
	return true;
}


static void
test(const char* name, void (*handler)(int), int flags, bool expectStatus)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handler;
	action.sa_flags = flags;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGCHLD, &action, NULL) != 0
		|| !fork_children_and_let_them_die()) {
		check(false, "set up");
		return;
	}

	int status;
	errno = 0;
	pid_t result = waitpid(-1, &status, 0);
	int error = errno;
	printf("%s: waitpid(-1) returned %d (%s)\n", name, (int)result,
		result < 0 ? strerror(error) : "a child");

	if (expectStatus) {
		check(result > 0, name);
	} else
		check(result == -1 && error == ECHILD, name);

	// reap whatever is left for the next part
	while (waitpid(-1, &status, 0) > 0) {
	}
}


int
main()
{
	test("default SIGCHLD, dead children are waited for", SIG_DFL, 0, true);
	test("SIGCHLD ignored, dead children leave no status", SIG_IGN, 0,
		false);
	test("SA_NOCLDWAIT, dead children leave no status", SIG_DFL,
		SA_NOCLDWAIT, false);

	if (sFailures != 0) {
		printf("FAILED: %d\n", sFailures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
