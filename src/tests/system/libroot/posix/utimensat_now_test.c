/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * utimensat() and futimens() set a time given as UTIME_NOW to the current
 * time, whatever its tv_sec, and leave one given as UTIME_OMIT alone.
 *
 * Usage: utimensat_now_test [<directory>]
 * The test file is created in <directory>, by default in /tmp. The access
 * time is only checked on a volume that stores the one it is given (BFS and
 * ramfs do not).
 */


#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


#define OLD_TIME			400497753
#define OLD_ACCESS_TIME		300000000


static int sFailures = 0;


static void
check(int condition, const char* what, time_t value)
{
	printf("%s: %s (%ld)\n", condition ? "PASS" : "FAIL", what, (long)value);
	if (!condition)
		sFailures++;
}


static int
is_now(time_t value, time_t now)
{
	return value >= now - 2 && value <= now + 2;
}


int
main(int argc, char** argv)
{
	/* declarations first and no line comments: gcc 2.95 compiles this as C89 */
	char path[1024];
	struct timespec old[2] = { { OLD_ACCESS_TIME, 0 }, { OLD_TIME, 0 } };
	/* tv_sec is ignored with UTIME_NOW; libuv, for one, sets it to UTIME_NOW */
	struct timespec times[2] = { { 0, UTIME_OMIT }, { UTIME_NOW, UTIME_NOW } };
	struct timespec times2[2] = { { 0, UTIME_NOW }, { 0, UTIME_OMIT } };
	struct timespec times3[2] = { { 12345, UTIME_NOW }, { 12345, UTIME_NOW } };
	struct timespec bad[2] = { { 0, UTIME_OMIT }, { 0, 1000000002 } };
	struct stat st;
	time_t now;
	int checkAccessTime;
	int fd;

	snprintf(path, sizeof(path), "%s/utimensat_now_test.%d",
		argc > 1 ? argv[1] : "/tmp", (int)getpid());
	fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0) {
		printf("FAIL: cannot create %s\n", path);
		return 1;
	}

	futimens(fd, old);
	fstat(fd, &st);
	checkAccessTime = st.st_atim.tv_sec == OLD_ACCESS_TIME;
	if (!checkAccessTime) {
		printf("note: the volume does not store the access time it is "
			"given, not checking access times\n");
	}
	now = time(NULL);

	check(futimens(fd, times) == 0, "futimens(OMIT, NOW)", 0);
	fstat(fd, &st);
	check(is_now(st.st_mtim.tv_sec, now), "modification time is now",
		st.st_mtim.tv_sec);
	if (checkAccessTime) {
		check(st.st_atim.tv_sec == OLD_ACCESS_TIME, "access time left alone",
			st.st_atim.tv_sec);
	}

	futimens(fd, old);
	check(utimensat(AT_FDCWD, path, times2, 0) == 0, "utimensat(NOW, OMIT)",
		0);
	fstat(fd, &st);
	check(st.st_mtim.tv_sec == OLD_TIME, "modification time left alone",
		st.st_mtim.tv_sec);
	if (checkAccessTime) {
		check(is_now(st.st_atim.tv_sec, now), "access time is now",
			st.st_atim.tv_sec);
	}

	futimens(fd, old);
	check(futimens(fd, times3) == 0, "futimens(NOW, NOW) with a tv_sec", 0);
	fstat(fd, &st);
	check(is_now(st.st_mtim.tv_sec, now), "modification time is now",
		st.st_mtim.tv_sec);
	if (checkAccessTime) {
		check(is_now(st.st_atim.tv_sec, now), "access time is now",
			st.st_atim.tv_sec);
	}

	/* the same by path: the build tools' utimensat() takes another way */
	futimens(fd, old);
	check(utimensat(AT_FDCWD, path, times3, 0) == 0,
		"utimensat(NOW, NOW) with a tv_sec", 0);
	fstat(fd, &st);
	check(is_now(st.st_mtim.tv_sec, now), "modification time is now",
		st.st_mtim.tv_sec);
	if (checkAccessTime) {
		check(is_now(st.st_atim.tv_sec, now), "access time is now",
			st.st_atim.tv_sec);
	}

	check(futimens(fd, bad) != 0, "an invalid tv_nsec is refused", 0);

	close(fd);
	unlink(path);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
