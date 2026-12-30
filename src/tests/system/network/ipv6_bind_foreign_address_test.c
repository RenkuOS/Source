/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	bind() of an IPv6 socket to an address that is not one of this host's
	has to fail with EADDRNOTAVAIL, as it does for IPv4. It failed with
	B_ERROR ("General system error"), which portable programs do not
	expect (libuv's tcp_bind6_error_addrnotavail).

	Usage: ipv6_bind_foreign_address_test. Exit status 0: PASS.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int
bind_foreign(int family, int type, const char* text)
{
	struct sockaddr_storage storage;
	socklen_t length;
	int result;
	int fd = socket(family, type, 0);
	if (fd < 0)
		return errno;

	memset(&storage, 0, sizeof(storage));
	if (family == AF_INET6) {
		struct sockaddr_in6* address = (struct sockaddr_in6*)&storage;
		address->sin6_family = AF_INET6;
		address->sin6_len = sizeof(struct sockaddr_in6);
		inet_pton(AF_INET6, text, &address->sin6_addr);
		length = sizeof(struct sockaddr_in6);
	} else {
		struct sockaddr_in* address = (struct sockaddr_in*)&storage;
		address->sin_family = AF_INET;
		address->sin_len = sizeof(struct sockaddr_in);
		inet_pton(AF_INET, text, &address->sin_addr);
		length = sizeof(struct sockaddr_in);
	}

	errno = 0;
	result = bind(fd, (struct sockaddr*)&storage, length) == 0 ? 0 : errno;
	close(fd);
	return result;
}


static int
check(const char* what, int error, int expected)
{
	int ok = error == expected;
	printf("%s: %s: %s (%d)\n", ok ? "ok" : "FAILED", what,
		error == 0 ? "bound" : strerror(error), error);
	return ok ? 0 : 1;
}


int
main()
{
	int failures = 0;

	// 2001:db8::/32 and 192.0.2.0/24 are reserved for documentation
	failures += check("IPv6 TCP bind() to 2001:db8::4242",
		bind_foreign(AF_INET6, SOCK_STREAM, "2001:db8::4242"), EADDRNOTAVAIL);
	failures += check("IPv6 UDP bind() to 2001:db8::4242",
		bind_foreign(AF_INET6, SOCK_DGRAM, "2001:db8::4242"), EADDRNOTAVAIL);
	// for comparison, and to keep the two families in step
	failures += check("IPv4 TCP bind() to 192.0.2.42",
		bind_foreign(AF_INET, SOCK_STREAM, "192.0.2.42"), EADDRNOTAVAIL);
	failures += check("IPv4 UDP bind() to 192.0.2.42",
		bind_foreign(AF_INET, SOCK_DGRAM, "192.0.2.42"), EADDRNOTAVAIL);
	// binding to a local address still works
	failures += check("IPv6 TCP bind() to ::1",
		bind_foreign(AF_INET6, SOCK_STREAM, "::1"), 0);
	failures += check("IPv6 UDP bind() to ::",
		bind_foreign(AF_INET6, SOCK_DGRAM, "::"), 0);

	printf(failures == 0 ? "PASS\n" : "FAIL\n");
	return failures == 0 ? 0 : 1;
}
