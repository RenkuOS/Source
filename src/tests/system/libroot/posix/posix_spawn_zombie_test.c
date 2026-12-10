/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests that posix_spawn() reaps the child it forked when the exec fails,
	so that no zombie stays behind. Also checks that it neither hangs nor
	reports a wrong error when SIGCHLD is ignored, or when another thread
	waits for children at the same time.

	Exits 0 when all cases pass.
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


#define SPAWN_COUNT			2000
#define TIMEOUT_SECONDS		120

static const char* kMissingPath = "/nonexistent/posix_spawn_zombie_test";
static const bigtime_t kExitTimeout = 10000000;

static volatile bool sStopWaiter;


/*!	Spawns the missing program \a count times. Returns whether every call
	failed with ENOENT, after printing why not otherwise.
*/
static bool
spawn_missing(const char* name, int count)
{
	char* argv[] = { (char*)kMissingPath, NULL };
	posix_spawnattr_t attr;
	sigset_t mask;
	bool ok = true;

	// any flag makes posix_spawn() fork instead of using load_image()
	sigprocmask(SIG_SETMASK, NULL, &mask);
	posix_spawnattr_init(&attr);
	posix_spawnattr_setsigmask(&attr, &mask);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);

	for (int i = 0; i < count; i++) {
		pid_t pid;
		int error = posix_spawn(&pid, kMissingPath, NULL, &attr, argv, NULL);
		if (error != ENOENT) {
			printf("FAIL %s: posix_spawn() #%d returned %s\n", name, i,
				strerror(error));
			ok = false;
			break;
		}
	}

	posix_spawnattr_destroy(&attr);
	return ok;
}


/*!	Reaps the children that are left, waiting up to kExitTimeout for those
	still exiting. Returns whether there were none, after printing how many
	there were otherwise.
*/
static bool
check_no_children(const char* name)
{
	bigtime_t end = system_time() + kExitTimeout;
	int zombies = 0;
	pid_t pid;
	while ((pid = waitpid(-1, NULL, WNOHANG)) != -1) {
		if (pid > 0)
			zombies++;
		else if (system_time() < end)
			snooze(1000);
		else {
			printf("FAIL %s: children still running after %d s\n", name,
				(int)(kExitTimeout / 1000000));
			return false;
		}
	}

	if (errno != ECHILD) {
		printf("FAIL %s: waitpid(): %s\n", name, strerror(errno));
		return false;
	}
	if (zombies != 0) {
		printf("FAIL %s: %d of the children were left unreaped\n", name,
			zombies);
		return false;
	}
	return true;
}


static bool
test_no_zombies(void)
{
	const char* name = "no zombies";
	bool ok = spawn_missing(name, SPAWN_COUNT);
	ok &= check_no_children(name);
	if (ok)
		printf("ok   %s\n", name);
	return ok;
}


static bool
test_sigchld_ignored(void)
{
	const char* name = "SIGCHLD ignored";
	signal(SIGCHLD, SIG_IGN);
	bool ok = spawn_missing(name, SPAWN_COUNT / 10);
	signal(SIGCHLD, SIG_DFL);
	ok &= check_no_children(name);
	if (ok)
		printf("ok   %s\n", name);
	return ok;
}


static void*
waiter_thread(void* data)
{
	while (!sStopWaiter) {
		if (waitpid(-1, NULL, 0) < 0)
			snooze(100);
	}
	return NULL;
}


static bool
test_concurrent_wait(void)
{
	const char* name = "concurrent waitpid()";
	pthread_t thread;
	sStopWaiter = false;
	if (pthread_create(&thread, NULL, waiter_thread, NULL) != 0) {
		printf("FAIL %s: pthread_create() failed\n", name);
		return false;
	}

	bool ok = spawn_missing(name, SPAWN_COUNT / 4);
	sStopWaiter = true;
	pthread_join(thread, NULL);
	ok &= check_no_children(name);
	if (ok)
		printf("ok   %s\n", name);
	return ok;
}


int
main(void)
{
	// don't let the children inherit buffered output
	setvbuf(stdout, NULL, _IONBF, 0);

	// a hang fails the test
	alarm(TIMEOUT_SECONDS);

	bool ok = test_no_zombies();
	ok &= test_sigchld_ignored();
	ok &= test_concurrent_wait();

	printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
