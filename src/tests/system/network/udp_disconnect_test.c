/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * A UDP socket disconnected with connect(AF_UNSPEC) can send to any address
 * again, and send() without one fails with EDESTADDRREQ.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


// Loopback delivery is asynchronous: wait for the datagram first.
static int
wait_readable(int fd)
{
	struct pollfd pollFD = { fd, POLLIN, 0 };
	return poll(&pollFD, 1, 2000) == 1 && (pollFD.revents & POLLIN) != 0;
}


static void
check(int condition, const char* family, const char* what)
{
	printf("%s: %s: %s\n", condition ? "PASS" : "FAIL", family, what);
	if (!condition)
		sFailures++;
}


static void
test(int family, const char* name)
{
	struct sockaddr_storage address;
	socklen_t length;
	int receiver, sender;
	struct sockaddr unspecified;
	struct sockaddr_storage peer;
	socklen_t peerLength = sizeof(peer);
	char buffer[4];
	ssize_t bytes;

	memset(&address, 0, sizeof(address));
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		length = sizeof(*in);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_family = AF_INET6;
		in6->sin6_addr = in6addr_loopback;
		length = sizeof(*in6);
	}

	receiver = socket(family, SOCK_DGRAM, 0);
	if (bind(receiver, (struct sockaddr*)&address, length) != 0) {
		check(0, name, "bind the receiver");
		return;
	}
	getsockname(receiver, (struct sockaddr*)&address, &length);

	sender = socket(family, SOCK_DGRAM, 0);
	check(connect(sender, (struct sockaddr*)&address, length) == 0, name,
		"connect()");
	errno = 0;
	check(sendto(sender, "a", 1, 0, (struct sockaddr*)&address, length) < 0
			&& errno == EISCONN, name,
		"sendto() with an address on a connected socket fails with EISCONN");

	memset(&unspecified, 0, sizeof(unspecified));
	unspecified.sa_family = AF_UNSPEC;
	check(connect(sender, &unspecified, sizeof(unspecified)) == 0, name,
		"connect(AF_UNSPEC) disconnects");

	errno = 0;
	check(getpeername(sender, (struct sockaddr*)&peer, &peerLength) < 0
			&& errno == ENOTCONN, name,
		"getpeername() fails with ENOTCONN after the disconnect");

	check(sendto(sender, "b", 1, 0, (struct sockaddr*)&address, length) == 1,
		name, "sendto() with an address works after the disconnect");
	wait_readable(receiver);
	bytes = recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT);
	if (bytes == 1 && buffer[0] == 'a') {
		wait_readable(receiver);
		bytes = recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT);
	}
	check(bytes == 1 && buffer[0] == 'b', name, "the datagram arrives");

	errno = 0;
	check(send(sender, "c", 1, 0) < 0 && errno == EDESTADDRREQ, name,
		"send() without an address fails with EDESTADDRREQ after the "
		"disconnect");

	close(sender);
	close(receiver);
}


int
main()
{
	test(AF_INET, "IPv4");
	test(AF_INET6, "IPv6");

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
