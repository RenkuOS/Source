/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A TCP server that closes its listener after accepting a client binds
	a fresh listener to the same address and port with SO_REUSEADDR while
	the accepted connection is still open or closing (iperf3 -s -B <address>
	does this after every test). That bind must work: only a listener holds
	the address against SO_REUSEADDR. A second listener on it, and a bind
	without SO_REUSEADDR, must still fail.
*/


#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static int
bound_socket(const sockaddr_in& address, bool reuse)
{
	int sock = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	if (reuse)
		setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(sock, (const sockaddr*)&address, sizeof(address)) != 0) {
		int error = errno;
		close(sock);
		errno = error;
		return -1;
	}
	return sock;
}


int
main()
{
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int listener = bound_socket(address, true);
	socklen_t length = sizeof(address);
	if (listener < 0 || listen(listener, 1) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		perror("listener");
		return 1;
	}

	int client = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(client, (sockaddr*)&address, sizeof(address)) != 0) {
		perror("connect");
		return 1;
	}
	int accepted = accept(listener, NULL, NULL);
	check(accepted >= 0, "accept the client");
	close(listener);

	// the accepted connection is established on the listener's address
	int second = bound_socket(address, false);
	check(second < 0 && errno == EADDRINUSE,
		"bind without SO_REUSEADDR beside an open connection fails");

	listener = bound_socket(address, true);
	check(listener >= 0,
		"bind with SO_REUSEADDR beside an open connection works");
	check(listener >= 0 && listen(listener, 1) == 0, "and it can listen");

	second = bound_socket(address, true);
	check(second < 0 && errno == EADDRINUSE,
		"bind with SO_REUSEADDR beside a listener fails");

	// the server closes first: its side of the connection is closing.
	// Over loopback the old code also let this through after waiting for
	// the local connection, so this only guards against regressions; the
	// stuck FIN_WAIT_2 case was tested over the network interfaces of a
	// QEMU guest.
	close(listener);
	close(accepted);
	listener = bound_socket(address, true);
	check(listener >= 0,
		"bind with SO_REUSEADDR beside a closing connection works");

	close(listener);
	close(client);
	if (sFailures == 0)
		printf("all checks passed\n");
	return sFailures == 0 ? 0 : 1;
}
