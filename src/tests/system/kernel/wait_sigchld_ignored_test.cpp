/*
 * Copyright 2026, Thomas Lindell.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	POSIX: while SIGCHLD is ignored or SA_NOCLDWAIT is set, children leave
	no wait status; wait() waits for all of them to die and then fails with
	ECHILD. That must also hold for children that were already dead when
	wait() was called. Only dead children are concerned: a stopped child is
	still reported to waitpid(WUNTRACED).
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


static void
alarm_handler(int)
{
}


/*!	waitpid(WUNTRACED) must report a child that has stopped, also while
	SIGCHLD is ignored; it must not wait for the child to die. WNOWAIT leaves
	the stop to be reported again. Only the dead child differs: it leaves a
	status with the default action and none while SIGCHLD is ignored.
*/
static void
test_stopped_child(bool ignore)
{
	const char* mode = ignore ? "SIGCHLD ignored" : "default SIGCHLD";
	char name[128];

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = ignore ? SIG_IGN : SIG_DFL;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGCHLD, &action, NULL) != 0) {
		check(false, "set up");
		return;
	}

	// waitpid() would wait forever for the stopped child, if it passed over
	// the stop: let an alarm interrupt it then
	action.sa_handler = alarm_handler;
	sigaction(SIGALRM, &action, NULL);

	pid_t child = fork();
	if (child < 0) {
		check(false, "set up");
		return;
	}
	if (child == 0) {
		raise(SIGSTOP);
		_exit(0);
	}

	// give the child the time to stop
	usleep(500000);

	// WNOWAIT: the stop is reported and stays
	siginfo_t info;
	memset(&info, 0, sizeof(info));
	alarm(5);
	errno = 0;
	int waitResult = waitid(P_PID, child, &info, WSTOPPED | WNOWAIT);
	int error = errno;
	alarm(0);
	snprintf(name, sizeof(name),
		"%s, waitid(WSTOPPED | WNOWAIT) reports a stopped child", mode);
	printf("%s: returned %d (%s)\n", name, waitResult,
		waitResult < 0 ? strerror(error) : "ok");
	check(waitResult == 0 && info.si_pid == child
		&& info.si_code == CLD_STOPPED, name);

	alarm(5);
	int status = 0;
	errno = 0;
	pid_t result = waitpid(child, &status, WUNTRACED);
	error = errno;
	alarm(0);
	snprintf(name, sizeof(name),
		"%s, waitpid(WUNTRACED) reports the stopped child", mode);
	printf("%s: returned %d (%s)\n", name, (int)result,
		result < 0 ? strerror(error) : "the child");
	check(result == child && WIFSTOPPED(status), name);

	// that has consumed the stop
	status = 0;
	result = waitpid(child, &status, WUNTRACED | WNOHANG);
	snprintf(name, sizeof(name), "%s, the stop is reported once", mode);
	check(result == 0, name);

	kill(child, SIGKILL);
	alarm(5);
	status = 0;
	errno = 0;
	result = waitpid(child, &status, 0);
	error = errno;
	alarm(0);
	if (ignore) {
		check(result == -1 && error == ECHILD,
			"SIGCHLD ignored, the killed child leaves no status");
	} else {
		check(result == child && WIFSIGNALED(status)
				&& WTERMSIG(status) == SIGKILL,
			"default SIGCHLD, the killed child leaves its status");
	}

	action.sa_handler = SIG_DFL;
	sigaction(SIGALRM, &action, NULL);
	sigaction(SIGCHLD, &action, NULL);
}


int
main()
{
	test("default SIGCHLD, dead children are waited for", SIG_DFL, 0, true);
	test("SIGCHLD ignored, dead children leave no status", SIG_IGN, 0,
		false);
	test("SA_NOCLDWAIT, dead children leave no status", SIG_DFL,
		SA_NOCLDWAIT, false);
	test_stopped_child(false);
	test_stopped_child(true);

	if (sFailures != 0) {
		printf("FAILED: %d\n", sFailures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
