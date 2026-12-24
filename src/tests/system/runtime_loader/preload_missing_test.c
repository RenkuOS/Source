/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Starts /bin/true with an LD_PRELOAD that names a library that does not
	exist, alone and next to one that does. The runtime loader crashed in
	update_image_flags_recursively() on the NULL entry the missing library
	left in the program's list of needed images, or refused to start the
	program. Like glibc, it now warns and leaves the missing library out.

	Usage: preload_missing_test. Exit status 0: PASS.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>


static int
run_true(const char* preload)
{
	int status;
	int i;
	pid_t child = fork();
	if (child < 0)
		return -1;
	if (child == 0) {
		setenv("LD_PRELOAD", preload, 1);
		execl("/bin/true", "true", (char*)NULL);
		_exit(127);
	}

	// A program that crashes is held by the debug server: wait for it
	// for 10 seconds only.
	for (i = 0; ; i++) {
		pid_t result = waitpid(child, &status, WNOHANG);
		if (result == child)
			break;
		if (result < 0)
			return -1;
		if (i == 100) {
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
			return 2000;
		}
		usleep(100000);
	}
	if (WIFSIGNALED(status))
		return 1000 + WTERMSIG(status);
	return WEXITSTATUS(status);
}


int
main()
{
	// libbsd.so is named without a path: the loader then takes the one for
	// the architecture of /bin/true, which on the x86_gcc2 hybrid is not
	// the one in /boot/system/lib.
	static const char* kPreloads[] = {
		"/nonexistent.so",
		"libbsd.so /nonexistent.so",
		"/nonexistent.so libbsd.so",
		"/nonexistent.so /nonexistent2.so",
		"libbsd.so",
	};

	int failures = 0;
	size_t i;
	for (i = 0; i < sizeof(kPreloads) / sizeof(kPreloads[0]); i++) {
		int result = run_true(kPreloads[i]);
		printf("LD_PRELOAD=\"%s\" /bin/true: ", kPreloads[i]);
		if (result == 2000)
			printf("did not end within 10 s (crashed)\n");
		else if (result >= 1000)
			printf("killed by signal %d\n", result - 1000);
		else
			printf("exit status %d\n", result);
		if (result != 0)
			failures++;
	}

	printf(failures == 0 ? "PASS\n" : "FAIL\n");
	return failures == 0 ? 0 : 1;
}
