/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Makes more connections on this computer than there are ports. A closed
	connection used to keep its port for minutes, so that connect() and bind()
	failed with "Address in use" for the whole system once all were used up.

	Usage: tcp_port_reuse_test [connections]
	The first half of the connections is closed by the client first, the other
	half by the server.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int
fail(const char* what, int i)
{
	fprintf(stderr, "FAILED: %s, connection %d: %s\n", what, i,
		strerror(errno));
	return 1;
}


static int
bind_any(struct sockaddr_in* address)
{
	socklen_t length = sizeof(*address);
	int socket_ = socket(AF_INET, SOCK_STREAM, 0);
	if (socket_ < 0)
		return -1;

	memset(address, 0, sizeof(*address));
	address->sin_family = AF_INET;
	address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(socket_, (struct sockaddr*)address, sizeof(*address)) != 0
		|| getsockname(socket_, (struct sockaddr*)address, &length) != 0) {
		int error = errno;
		close(socket_);
		errno = error;
		return -1;
	}

	return socket_;
}


int
main(int argc, char** argv)
{
	int count = argc > 1 ? atoi(argv[1]) : 70000;
	struct sockaddr_in address, held, other;
	int i;

	int listener = bind_any(&address);
	int holder = bind_any(&held);
		/* a port in use, that must not be given to anyone else */
	if (listener < 0 || holder < 0)
		return fail("bind()", 0);
	if (listen(listener, 10) != 0)
		return fail("listen()", 0);

	for (i = 0; i < count; i++) {
		socklen_t length = sizeof(other);
		char byte = (char)i;
		char received = 0;
		int client = socket(AF_INET, SOCK_STREAM, 0);
		int server;

		if (client < 0)
			return fail("socket()", i);
		if (connect(client, (struct sockaddr*)&address, sizeof(address)) != 0)
			return fail("connect()", i);
		server = accept(listener, (struct sockaddr*)&other, &length);
		if (server < 0)
			return fail("accept()", i);
		if (other.sin_port == held.sin_port
			|| other.sin_port == address.sin_port) {
			errno = EADDRINUSE;
			return fail("got a port somebody else has", i);
		}

		/* the new connection must be ours, not a leftover of an old one */
		if (send(client, &byte, 1, 0) != 1)
			return fail("send()", i);
		if (recv(server, &received, 1, 0) != 1 || received != byte)
			return fail("recv()", i);

		if (i < count / 2) {
			close(client);
			close(server);
		} else {
			close(server);
			close(client);
		}
	}

	i = bind_any(&other);
	if (i < 0)
		return fail("bind() after all", count);
	close(i);

	printf("passed: %d connections\n", count);
	return 0;
}
