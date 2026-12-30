/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	After shutdown(SHUT_RD) of a connected TCP socket, recv() returns what
	is still queued and then 0, the end of the stream, as on Linux and the
	BSDs: also with MSG_DONTWAIT or on a non-blocking socket, which used to
	fail with EWOULDBLOCK instead. A connection that is still open, and was
	not shut down, has to keep failing with EWOULDBLOCK. Checked on the
	connecting and on the accepted side.
*/


#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int ok, const char* side, const char* what)
{
	printf("%s: %s side: %s\n", ok ? "ok  " : "FAIL", side, what);
	if (!ok)
		sFailures++;
}


/*!	Connects a pair of loopback TCP sockets. */
static int
connect_pair(int* _connecting, int* _accepted)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	int server;

	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	server = socket(AF_INET, SOCK_STREAM, 0);
	if (server < 0 || bind(server, (struct sockaddr*)&address, length) != 0
		|| listen(server, 1) != 0
		|| getsockname(server, (struct sockaddr*)&address, &length) != 0) {
		return -1;
	}

	*_connecting = socket(AF_INET, SOCK_STREAM, 0);
	if (*_connecting < 0 || connect(*_connecting,
			(struct sockaddr*)&address, sizeof(address)) != 0) {
		return -1;
	}
	*_accepted = accept(server, NULL, NULL);
	close(server);
	return *_accepted < 0 ? -1 : 0;
}


/*!	Waits until \a fd has something to read. */
static int
wait_readable(int fd)
{
	struct pollfd poller = { fd, POLLIN, 0 };
	return poll(&poller, 1, 2000) == 1;
}


static void
run(const char* side, int reader, int writer)
{
	char buffer[16];
	ssize_t bytes;

	errno = 0;
	check(recv(reader, buffer, sizeof(buffer), MSG_DONTWAIT) == -1
			&& errno == EWOULDBLOCK,
		side, "an open connection with nothing queued would block");

	check(send(writer, "abc", 3, 0) == 3 && wait_readable(reader)
			&& shutdown(reader, SHUT_RD) == 0,
		side, "three bytes arrive, then reading is shut down");

	errno = 0;
	bytes = recv(reader, buffer, sizeof(buffer), MSG_DONTWAIT);
	check(bytes == 3 && memcmp(buffer, "abc", 3) == 0,
		side, "MSG_DONTWAIT still reads what was queued");

	errno = 0;
	bytes = recv(reader, buffer, sizeof(buffer), MSG_DONTWAIT);
	if (bytes != 0)
		printf("      (got %zd, %s)\n", bytes, strerror(errno));
	check(bytes == 0, side, "then MSG_DONTWAIT reads the end of the stream");

	fcntl(reader, F_SETFL, fcntl(reader, F_GETFL) | O_NONBLOCK);
	errno = 0;
	bytes = recv(reader, buffer, sizeof(buffer), 0);
	check(bytes == 0, side, "so does a non-blocking socket");

	fcntl(reader, F_SETFL, fcntl(reader, F_GETFL) & ~O_NONBLOCK);
	check(recv(reader, buffer, sizeof(buffer), 0) == 0,
		side, "and a blocking recv(), as before");
}


int
main()
{
	int connecting, accepted;
	if (connect_pair(&connecting, &accepted) != 0) {
		printf("tcp_shutdown_read_test: loopback connection: %s\n",
			strerror(errno));
		return 2;
	}
	run("connecting", connecting, accepted);
	close(connecting);
	close(accepted);

	if (connect_pair(&connecting, &accepted) != 0) {
		printf("tcp_shutdown_read_test: loopback connection: %s\n",
			strerror(errno));
		return 2;
	}
	run("accepted", accepted, connecting);
	close(connecting);
	close(accepted);

	if (sFailures > 0) {
		printf("tcp_shutdown_read_test: %d check(s) failed\n", sFailures);
		return 1;
	}
	puts("tcp_shutdown_read_test: all checks passed");
	return 0;
}
