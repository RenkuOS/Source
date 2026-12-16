/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * connect() of an AF_UNIX socket to a path that is not a socket fails with
 * ECONNREFUSED, as on Linux.
 */


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s (%s)\n", condition ? "PASS" : "FAIL", what, strerror(errno));
	if (!condition)
		sFailures++;
}


int
main()
{
	struct sockaddr_un address;
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	snprintf(address.sun_path, sizeof(address.sun_path),
		"/tmp/unix_connect_non_socket_test.%d", (int)getpid());
	close(open(address.sun_path, O_CREAT | O_WRONLY, 0644));

	int types[] = { SOCK_STREAM, SOCK_DGRAM };
	const char* names[] = { "SOCK_STREAM", "SOCK_DGRAM" };
	for (int i = 0; i < 2; i++) {
		int fd = socket(AF_UNIX, types[i], 0);
		errno = 0;
		int result = connect(fd, (struct sockaddr*)&address, sizeof(address));
		char what[128];
		snprintf(what, sizeof(what), "%s connect() to a regular file fails "
			"with ECONNREFUSED", names[i]);
		check(result < 0 && errno == ECONNREFUSED, what);
		close(fd);
	}
	unlink(address.sun_path);

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	errno = 0;
	int result = connect(fd, (struct sockaddr*)&address, sizeof(address));
	check(result < 0 && errno == ENOENT,
		"connect() to a missing path still fails with ENOENT");
	close(fd);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
