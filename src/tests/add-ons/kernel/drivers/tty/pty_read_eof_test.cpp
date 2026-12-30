/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Once the follower side of a pty has been opened and closed again, a
	read() on the leader must fail with EIO, not EBADF: the leader's own
	descriptor is still perfectly valid. Programs driving a child through a
	pty use that EIO to notice the child has gone. This must hold both for a
	read that starts after the follower closed and for one that is already
	waiting when it does.
*/


#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>


struct BlockedRead {
	int		fd;
	ssize_t	bytesRead;
	int		error;
};


static int
check(const char* what, bool ok, const char* detail)
{
	printf("%-44s %s%s%s\n", what, ok ? "ok" : "FAILED",
		ok ? "" : ": ", ok ? "" : detail);
	return ok ? 0 : 1;
}


static bool
open_pty(int& leader, int& follower)
{
	leader = posix_openpt(O_RDWR | O_NOCTTY);
	if (leader < 0) {
		printf("posix_openpt: %s\n", strerror(errno));
		return false;
	}
	if (grantpt(leader) != 0 || unlockpt(leader) != 0) {
		printf("grantpt/unlockpt: %s\n", strerror(errno));
		return false;
	}

	char name[PATH_MAX];
	if (ptsname_r(leader, name, sizeof(name)) != 0) {
		printf("ptsname_r: %s\n", strerror(errno));
		return false;
	}

	follower = open(name, O_RDWR | O_NOCTTY);
	if (follower < 0) {
		printf("open(%s): %s\n", name, strerror(errno));
		return false;
	}
	return true;
}


static void*
blocked_read(void* data)
{
	BlockedRead* request = (BlockedRead*)data;
	char buffer[64];
	errno = 0;
	request->bytesRead = read(request->fd, buffer, sizeof(buffer));
	request->error = errno;
	return NULL;
}


/*!	The follower closes, then the leader reads. */
static int
test_read_after_close(void)
{
	int leader, follower;
	if (!open_pty(leader, follower))
		return 1;

	char buffer[64];
	write(follower, "x\n", 2);
	ssize_t bytesRead = read(leader, buffer, sizeof(buffer));
	int failed = check("leader reads what the follower wrote", bytesRead > 0,
		bytesRead < 0 ? strerror(errno) : "no data");

	close(follower);

	errno = 0;
	bytesRead = read(leader, buffer, sizeof(buffer));
	const int readError = errno;
		// before check() prints, which may change errno
	failed |= check("read after the follower closed fails", bytesRead < 0,
		"it succeeded");
	failed |= check("  and fails with EIO, not EBADF", readError == EIO,
		strerror(readError));

	close(leader);
	return failed;
}


/*!	The leader is already blocked in read() when the follower closes. */
static int
test_read_waiting_at_close(void)
{
	int leader, follower;
	if (!open_pty(leader, follower))
		return 1;

	BlockedRead request = { leader, 0, 0 };
	pthread_t thread;
	if (pthread_create(&thread, NULL, blocked_read, &request) != 0) {
		printf("pthread_create: %s\n", strerror(errno));
		return 1;
	}

	// Close only once the reader waits in read(): a read that starts after
	// the close doesn't test the wake-up.
	const thread_id reader = get_pthread_thread_id(thread);
	bool waiting = false;
	for (int i = 0; i < 200 && !waiting; i++) {
		usleep(10000);
		thread_info info;
		waiting = get_thread_info(reader, &info) == B_OK
			&& info.state == B_THREAD_WAITING;
	}
	close(follower);
	pthread_join(thread, NULL);

	int failed = check("reader waits in read() before the close", waiting,
		"it never blocked");
	failed |= check("waiting read fails when the follower closes",
		request.bytesRead < 0, "it succeeded");
	failed |= check("  and fails with EIO, not EBADF", request.error == EIO,
		strerror(request.error));

	close(leader);
	return failed;
}


int
main(void)
{
	// A waiting read that is never woken would hang the test otherwise.
	alarm(10);

	int failed = test_read_after_close();
	failed |= test_read_waiting_at_close();

	printf("%s\n", failed != 0 ? "FAILED" : "all ok");
	return failed;
}
