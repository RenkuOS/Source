/*
 * Copyright 2026, idumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Once the follower side of a pty has been opened and closed again, a
	read() on the leader must fail with EIO, not EBADF: the leader's own
	descriptor is still perfectly valid. Programs driving a child through a
	pty use that EIO to notice the child has gone.
*/


#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static int
check(const char* what, bool ok, const char* detail)
{
	printf("%-44s %s%s%s\n", what, ok ? "ok" : "FAILED",
		ok ? "" : ": ", ok ? "" : detail);
	return ok ? 0 : 1;
}


int
main(void)
{
	int leader = posix_openpt(O_RDWR | O_NOCTTY);
	if (leader < 0) {
		printf("posix_openpt: %s\n", strerror(errno));
		return 1;
	}
	if (grantpt(leader) != 0 || unlockpt(leader) != 0) {
		printf("grantpt/unlockpt: %s\n", strerror(errno));
		return 1;
	}

	char name[PATH_MAX];
	if (ptsname_r(leader, name, sizeof(name)) != 0) {
		printf("ptsname_r: %s\n", strerror(errno));
		return 1;
	}

	int follower = open(name, O_RDWR | O_NOCTTY);
	if (follower < 0) {
		printf("open(%s): %s\n", name, strerror(errno));
		return 1;
	}

	char buffer[64];
	write(follower, "x\n", 2);
	ssize_t bytesRead = read(leader, buffer, sizeof(buffer));
	int failed = check("leader reads what the follower wrote", bytesRead > 0,
		bytesRead < 0 ? strerror(errno) : "no data");

	close(follower);

	errno = 0;
	bytesRead = read(leader, buffer, sizeof(buffer));
	failed |= check("read after the follower closed fails", bytesRead < 0,
		"it succeeded");
	failed |= check("  and fails with EIO, not EBADF", errno == EIO,
		strerror(errno));

	close(leader);
	printf("%s\n", failed != 0 ? "FAILED" : "all ok");
	return failed;
}
