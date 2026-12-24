/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * posix_spawn_file_actions_add*() must reject bad descriptors with EBADF
 * (POSIX), and spawning a program that cannot be executed must be reported
 * either by posix_spawn() itself or by a child exit status of 127, as the
 * gnulib execute/spawn tests (m4 make check, haikuports#174) expect.
 */


#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


extern char** environ;

static int sFailures = 0;


static void
check(const char* what, int result, int expected)
{
	if (result == expected) {
		printf("ok   %s\n", what);
		return;
	}
	printf("FAIL %s: got %d (%s), expected %d (%s)\n", what, result,
		strerror(result), expected, strerror(expected));
	sFailures++;
}


/*!	Spawns \a path and returns 127 when posix_spawn() fails or the child
	exits with 127, as gnulib's execute() does; otherwise the exit status.
*/
static int
spawn_status(const char* path, int usePath)
{
	char* argv[] = { (char*)path, NULL };
	pid_t pid;
	int status;
	int error = usePath
		? posix_spawnp(&pid, path, NULL, NULL, argv, environ)
		: posix_spawn(&pid, path, NULL, NULL, argv, environ);
	if (error != 0)
		return 127;
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}


int
main()
{
	posix_spawn_file_actions_t actions;
	const long openMax = sysconf(_SC_OPEN_MAX);

	if (posix_spawn_file_actions_init(&actions) != 0) {
		printf("FAIL posix_spawn_file_actions_init\n");
		return 1;
	}

	check("adddup2(-1, 2)", posix_spawn_file_actions_adddup2(&actions, -1, 2),
		EBADF);
	check("adddup2(2, -1)", posix_spawn_file_actions_adddup2(&actions, 2, -1),
		EBADF);
	check("adddup2(OPEN_MAX, 2)",
		posix_spawn_file_actions_adddup2(&actions, openMax, 2), EBADF);
	check("adddup2(2, OPEN_MAX)",
		posix_spawn_file_actions_adddup2(&actions, 2, openMax), EBADF);
	check("adddup2(2, 3)", posix_spawn_file_actions_adddup2(&actions, 2, 3), 0);
	check("addclose(-1)", posix_spawn_file_actions_addclose(&actions, -1),
		EBADF);
	check("addclose(OPEN_MAX)",
		posix_spawn_file_actions_addclose(&actions, openMax), EBADF);
	check("addopen(-1)", posix_spawn_file_actions_addopen(&actions, -1,
		"/dev/null", 0, 0), EBADF);
	check("addfchdir(-1)", posix_spawn_file_actions_addfchdir(&actions, -1),
		EBADF);
	posix_spawn_file_actions_destroy(&actions);

	check("spawn of a missing program -> 127",
		spawn_status("/boot/system/non-existing-program", 0), 127);
	check("spawnp of a missing program -> 127",
		spawn_status("non-existing-program-in-path", 1), 127);

	// A script without "#!" is not executable by exec*() (ENOEXEC);
	// posix_spawn must not fall back to running it with a shell.
	{
		char script[] = "/tmp/posix_spawn_file_actions_test_XXXXXX";
		int fd = mkstemp(script);
		if (fd < 0) {
			printf("FAIL mkstemp\n");
			sFailures++;
		} else {
			const char body[] = "exit 0\n";
			write(fd, body, sizeof(body) - 1);
			close(fd);
			chmod(script, 0755);
			check("spawn of a script without #! -> 127",
				spawn_status(script, 0), 127);
			unlink(script);
		}
	}

	if (sFailures != 0) {
		printf("%d failure(s)\n", sFailures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
