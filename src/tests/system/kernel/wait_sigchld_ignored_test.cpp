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

	What counts is the disposition when the child dies. A child that died
	before SIGCHLD was ignored keeps its status until it is waited for, and
	one that died while it was ignored has none, even if SIGCHLD is set back
	to its default later.
*/


#include <errno.h>
#include <pthread.h>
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


static void
set_sigchld(void (*handler)(int), int flags)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handler;
	action.sa_flags = flags;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGCHLD, &action, NULL) != 0)
		check(false, "sigaction()");
}


/*!	Lets the children leave no status, with SIG_IGN or with SA_NOCLDWAIT. */
static void
ignore_children(bool ignore)
{
	set_sigchld(ignore ? SIG_IGN : SIG_DFL, ignore ? 0 : SA_NOCLDWAIT);
}


static pid_t
fork_child(int exitCode, pid_t group = -1)
{
	pid_t child = fork();
	if (child == 0) {
		if (group >= 0)
			setpgid(0, group);
		_exit(exitCode);
	}
	if (child < 0)
		check(false, "fork()");
	return child;
}


/*!	Forks a child that leaves a status and returns when it is dead. */
static pid_t
fork_dead_child(int exitCode, pid_t group = -1)
{
	pid_t child = fork_child(exitCode, group);
	siginfo_t info;
	if (child > 0 && waitid(P_PID, child, &info, WEXITED | WNOWAIT) != 0)
		check(false, "waitid(WEXITED | WNOWAIT)");
	return child;
}


/*!	Waits until a child that leaves no status is gone. */
static bool
wait_until_gone(pid_t child)
{
	for (int i = 0; i < 5000; i++) {
		if (kill(child, 0) != 0 && errno == ESRCH)
			return true;
		usleep(1000);
	}
	return false;
}


/*!	Calls waitpid() and checks for the given result. An alarm ends a wait that
	would not return.
*/
static void
expect_wait(const char* mode, const char* what, pid_t child, int flags,
	pid_t expected, int expectedError, int expectedCode)
{
	int status = 0;
	errno = 0;
	alarm(10);
	pid_t result = waitpid(child, &status, flags);
	int error = errno;
	alarm(0);

	bool ok = result == expected;
	if (expected < 0)
		ok = ok && error == expectedError;
	else if (expected > 0) {
		ok = ok && WIFEXITED(status)
			&& WEXITSTATUS(status) == expectedCode;
	}

	char name[256];
	snprintf(name, sizeof(name), "%s: %s", mode, what);
	if (!ok) {
		printf("%s: waitpid() returned %d (%s), status %#x, expected %d\n",
			name, (int)result, result < 0 ? strerror(error) : "ok", status,
			(int)expected);
	}
	check(ok, name);
}


/*!	The children die while SIGCHLD is at its default; then the parent ignores
	it, and waits.
*/
static void
test_dead_before_ignored(bool ignore)
{
	const char* mode = ignore ? "died before SIG_IGN"
		: "died before SA_NOCLDWAIT";

	set_sigchld(SIG_DFL, 0);
	pid_t child = fork_dead_child(7);
	ignore_children(ignore);
	expect_wait(mode, "waitpid(pid)", child, 0, child, 0, 7);
	expect_wait(mode, "only once", child, 0, -1, ECHILD, 0);

	set_sigchld(SIG_DFL, 0);
	child = fork_dead_child(8);
	ignore_children(ignore);
	expect_wait(mode, "waitpid(-1)", -1, 0, child, 0, 8);
	expect_wait(mode, "nothing left", -1, 0, -1, ECHILD, 0);

	set_sigchld(SIG_DFL, 0);
	child = fork_dead_child(9);
	ignore_children(ignore);
	expect_wait(mode, "waitpid(pid, WNOHANG)", child, WNOHANG, child, 0, 9);

	// WNOWAIT leaves the status
	set_sigchld(SIG_DFL, 0);
	child = fork_dead_child(10);
	ignore_children(ignore);
	char name[128];
	for (int i = 0; i < 2; i++) {
		siginfo_t info;
		memset(&info, 0, sizeof(info));
		int result = waitid(P_ALL, 0, &info, WEXITED | WNOWAIT | WNOHANG);
		snprintf(name, sizeof(name), "%s: waitid(WNOWAIT), call %d", mode,
			i + 1);
		check(result == 0 && info.si_pid == child
			&& info.si_code == CLD_EXITED && info.si_status == 10, name);
	}
	expect_wait(mode, "waitpid(pid) after WNOWAIT", child, 0, child, 0, 10);

	// by process group
	set_sigchld(SIG_DFL, 0);
	child = fork_dead_child(11, 0);
	ignore_children(ignore);
	expect_wait(mode, "waitpid(-group)", -child, 0, child, 0, 11);
	expect_wait(mode, "nothing left in the group", -child, 0, -1, ECHILD, 0);

	set_sigchld(SIG_DFL, 0);
}


/*!	Children that died before and after the parent started to ignore SIGCHLD:
	only the former have a status. The latter are many, so that they would
	push out the former, if they were kept.
*/
static void
test_mixed(bool ignore)
{
	const char* mode = ignore ? "mixed, SIG_IGN" : "mixed, SA_NOCLDWAIT";
	const int kOld = 3;
	const int kNew = 50;

	set_sigchld(SIG_DFL, 0);
	pid_t old[kOld];
	for (int i = 0; i < kOld; i++)
		old[i] = fork_dead_child(20 + i);

	ignore_children(ignore);
	pid_t last = -1;
	bool gone = true;
	for (int i = 0; i < kNew; i++) {
		last = fork_child(1);
		gone = gone && wait_until_gone(last);
	}
	char name[128];
	snprintf(name, sizeof(name), "%s: ignored children are gone", mode);
	check(gone, name);
	expect_wait(mode, "waitpid(pid) of an ignored child", last, 0, -1, ECHILD,
		0);

	// one that lives while the old ones are collected
	int fds[2];
	if (pipe(fds) != 0) {
		check(false, "pipe()");
		return;
	}
	pid_t living = fork();
	if (living == 0) {
		char buffer;
		close(fds[1]);
		while (read(fds[0], &buffer, 1) < 0 && errno == EINTR) {
		}
		_exit(2);
	}
	close(fds[0]);

	int found = 0;
	for (int i = 0; i < kOld; i++) {
		int status;
		alarm(10);
		pid_t result = waitpid(-1, &status, 0);
		alarm(0);
		for (int k = 0; k < kOld; k++) {
			if (result == old[k] && WIFEXITED(status)
				&& WEXITSTATUS(status) == 20 + k) {
				old[k] = -1;
				found++;
			}
		}
	}
	snprintf(name, sizeof(name), "%s: waitpid(-1) returns each old child",
		mode);
	check(found == kOld, name);

	expect_wait(mode, "waitpid(-1, WNOHANG), a child lives", -1, WNOHANG, 0, 0,
		0);
	close(fds[1]);
	expect_wait(mode, "waitpid(-1) waits for the living child", -1, 0, -1,
		ECHILD, 0);
	check(kill(living, 0) != 0 && errno == ESRCH,
		"the living child is gone then");

	set_sigchld(SIG_DFL, 0);
}


/*!	The child dies while SIGCHLD is ignored, then the parent sets it back. */
static void
test_dead_while_ignored(bool ignore)
{
	const char* mode = ignore ? "died with SIG_IGN" : "died with SA_NOCLDWAIT";

	ignore_children(ignore);
	pid_t child = fork_child(3);
	bool gone = wait_until_gone(child);
	set_sigchld(SIG_DFL, 0);
	check(gone, "the child is gone");
	expect_wait(mode, "waitpid(pid), default again", child, 0, -1, ECHILD, 0);
	expect_wait(mode, "waitpid(-1), default again", -1, 0, -1, ECHILD, 0);
}


struct killer_args {
	pid_t	child;
	bool	ignore;
	bool	ignoreAtDeath;
};


static void*
change_and_kill(void* _args)
{
	killer_args* args = (killer_args*)_args;
	usleep(200000);
	if (args->ignoreAtDeath)
		ignore_children(args->ignore);
	else
		set_sigchld(SIG_DFL, 0);
	kill(args->child, SIGKILL);
	return NULL;
}


/*!	The disposition changes while the parent is blocked in waitpid(). */
static void
test_change_while_waiting(bool ignore, bool ignoreAtDeath)
{
	if (ignoreAtDeath)
		set_sigchld(SIG_DFL, 0);
	else
		ignore_children(ignore);

	pid_t child = fork();
	if (child == 0) {
		while (true)
			pause();
	}

	killer_args args = { child, ignore, ignoreAtDeath };
	pthread_t thread;
	if (pthread_create(&thread, NULL, change_and_kill, &args) != 0) {
		check(false, "pthread_create()");
		return;
	}

	int status = 0;
	pid_t result;
	int error;
	do {
		errno = 0;
		result = waitpid(child, &status, 0);
		error = errno;
	} while (result < 0 && error == EINTR);
	pthread_join(thread, NULL);

	char name[128];
	snprintf(name, sizeof(name), "%s %s while the parent waits",
		ignore ? "SIG_IGN" : "SA_NOCLDWAIT", ignoreAtDeath ? "set" : "reset");
	if (ignoreAtDeath)
		check(result == -1 && error == ECHILD, name);
	else {
		check(result == child && WIFSIGNALED(status)
			&& WTERMSIG(status) == SIGKILL, name);
	}
	set_sigchld(SIG_DFL, 0);
}


static volatile bool sStopToggling;


static void*
toggle_disposition(void*)
{
	while (!sStopToggling) {
		set_sigchld(SIG_IGN, 0);
		set_sigchld(SIG_DFL, 0);
		set_sigchld(SIG_DFL, SA_NOCLDWAIT);
		set_sigchld(SIG_DFL, 0);
	}
	return NULL;
}


/*!	The disposition changes all the time while children die: a wait returns
	the right status or ECHILD, and nothing is left over.
*/
static void
test_toggle(int children)
{
	pthread_t thread;
	sStopToggling = false;
	if (pthread_create(&thread, NULL, toggle_disposition, NULL) != 0) {
		check(false, "pthread_create()");
		return;
	}

	int withStatus = 0;
	int without = 0;
	int wrong = 0;
	for (int i = 0; i < children; i++) {
		int code = i % 100 + 1;
		pid_t child = fork_child(code);
		int status = 0;
		pid_t result;
		do {
			result = waitpid(child, &status, 0);
		} while (result < 0 && errno == EINTR);
		if (result == child && WIFEXITED(status)
			&& WEXITSTATUS(status) == code) {
			withStatus++;
		} else if (result == -1 && errno == ECHILD)
			without++;
		else
			wrong++;
	}

	sStopToggling = true;
	pthread_join(thread, NULL);
	set_sigchld(SIG_DFL, 0);

	printf("disposition toggled: %d children, %d with a status, %d without, "
		"%d wrong\n", children, withStatus, without, wrong);
	check(wrong == 0, "disposition toggled while children die");
	expect_wait("disposition toggled", "nothing left", -1, 0, -1, ECHILD, 0);
}


/*!	A parent that ignores SIGCHLD dies before its own children do. */
static void
test_orphans()
{
	set_sigchld(SIG_DFL, 0);
	int fds[2];
	if (pipe(fds) != 0) {
		check(false, "pipe()");
		return;
	}
	pid_t child = fork();
	if (child == 0) {
		ignore_children(true);
		for (int i = 0; i < kChildren; i++) {
			if (fork() == 0) {
				usleep(100000);
				_exit(4);
			}
		}
		_exit(5);
	}
	close(fds[1]);
	expect_wait("orphans", "the parent's status", child, 0, child, 0, 5);
	char buffer;
	while (read(fds[0], &buffer, 1) < 0 && errno == EINTR) {
	}
	close(fds[0]);
	expect_wait("orphans", "are not ours", -1, 0, -1, ECHILD, 0);
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	test("default SIGCHLD, dead children are waited for", SIG_DFL, 0, true);
	test("SIGCHLD ignored, dead children leave no status", SIG_IGN, 0,
		false);
	test("SA_NOCLDWAIT, dead children leave no status", SIG_DFL,
		SA_NOCLDWAIT, false);
	test_stopped_child(false);
	test_stopped_child(true);

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = alarm_handler;
	sigemptyset(&action.sa_mask);
	sigaction(SIGALRM, &action, NULL);

	for (int i = 0; i < 2; i++) {
		bool ignore = i == 0;
		test_dead_before_ignored(ignore);
		test_mixed(ignore);
		test_dead_while_ignored(ignore);
		test_change_while_waiting(ignore, true);
		test_change_while_waiting(ignore, false);
	}
	test_toggle(300);
	test_orphans();

	if (sFailures != 0) {
		printf("FAILED: %d\n", sFailures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
