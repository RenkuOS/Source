/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	sendto() an unspecified address (INADDR_ANY, or :: for IPv6) with a
	port must deliver the datagram to that port on the loopback address, as
	connect() to it does, and as on Linux and the BSDs. Port 0 is still not a
	destination.
*/


#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures;


static void
fail(const char* family, const char* what)
{
	printf("FAIL %s: %s\n", family, what);
	sFailures++;
}


static void
test_family(int family)
{
	const char* name = family == AF_INET ? "IPv4" : "IPv6";

	int receiver = socket(family, SOCK_DGRAM, 0);
	if (receiver < 0) {
		printf("SKIP %s: socket(): %s\n", name, strerror(errno));
		return;
	}

	struct sockaddr_storage address;
	memset(&address, 0, sizeof(address));
	socklen_t length;
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_len = sizeof(*in);
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		length = sizeof(*in);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_len = sizeof(*in6);
		in6->sin6_family = AF_INET6;
		in6->sin6_addr = in6addr_loopback;
		length = sizeof(*in6);
	}
	if (bind(receiver, (struct sockaddr*)&address, length) != 0) {
		printf("SKIP %s: bind() to the loopback address: %s\n", name,
			strerror(errno));
		close(receiver);
		return;
	}
	if (getsockname(receiver, (struct sockaddr*)&address, &length) != 0) {
		fail(name, "getsockname()");
		close(receiver);
		return;
	}

	// The same port on the unspecified address.
	if (family == AF_INET)
		((struct sockaddr_in*)&address)->sin_addr.s_addr = htonl(INADDR_ANY);
	else
		((struct sockaddr_in6*)&address)->sin6_addr = in6addr_any;

	int sender = socket(family, SOCK_DGRAM, 0);
	static const char kMessage[] = "to the unspecified address";
	if (sendto(sender, kMessage, sizeof(kMessage), 0,
			(struct sockaddr*)&address, length) != (ssize_t)sizeof(kMessage)) {
		printf("FAIL %s: sendto() the unspecified address: %s\n", name,
			strerror(errno));
		sFailures++;
	} else {
		struct pollfd pollFD = { receiver, POLLIN, 0 };
		char buffer[64];
		if (poll(&pollFD, 1, 2000) != 1)
			fail(name, "the datagram did not arrive");
		else if (recv(receiver, buffer, sizeof(buffer), 0)
					!= (ssize_t)sizeof(kMessage)
				|| memcmp(buffer, kMessage, sizeof(kMessage)) != 0)
			fail(name, "a different datagram arrived");
		else
			printf("ok   %s: sendto() the unspecified address arrived\n",
				name);
	}

	// Port 0 is not a destination, whatever the address.
	if (family == AF_INET)
		((struct sockaddr_in*)&address)->sin_port = 0;
	else
		((struct sockaddr_in6*)&address)->sin6_port = 0;
	errno = 0;
	if (sendto(sender, kMessage, sizeof(kMessage), 0,
			(struct sockaddr*)&address, length) >= 0)
		fail(name, "sendto() the unspecified address, port 0, succeeded");
	else {
		printf("ok   %s: sendto() the unspecified address, port 0: %s\n",
			name, strerror(errno));
	}

	close(sender);
	close(receiver);
}


int
main()
{
	test_family(AF_INET);
	test_family(AF_INET6);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
