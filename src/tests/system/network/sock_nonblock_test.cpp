/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	A socket created with SOCK_NONBLOCK, by socket() or by accept4(), must
	not block: recv() with nothing queued fails with EAGAIN at once. Before
	the fix only the descriptor's open mode was O_NONBLOCK, the stack's
	socket stayed blocking, and recv() waited for data or the peer's close
	(curl sat there for a server's whole keep-alive timeout).
*/


#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
blocked(int)
{
	// recv() blocked: the socket is not non-blocking
	fprintf(stderr, "FAIL: recv() on a SOCK_NONBLOCK socket blocked\n");
	_exit(1);
}


static void
check_recv(int fd, const char* what)
{
	int flags = fcntl(fd, F_GETFL);
	if (flags < 0 || (flags & O_NONBLOCK) == 0) {
		fprintf(stderr, "FAIL: %s: F_GETFL has no O_NONBLOCK\n", what);
		sFailures++;
	}

	char buffer[16];
	alarm(5);
	ssize_t bytes = recv(fd, buffer, sizeof(buffer), 0);
	int error = errno;
	alarm(0);
	if (bytes != -1 || (error != EAGAIN && error != EWOULDBLOCK)) {
		fprintf(stderr, "FAIL: %s: recv() = %zd (%s), wanted EAGAIN\n",
			what, bytes, strerror(error));
		sFailures++;
	} else
		printf("ok: %s: recv() = EAGAIN at once\n", what);
}


int
main()
{
	signal(SIGALRM, blocked);

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t addrLen = sizeof(addr);
	if (listener < 0 || bind(listener, (sockaddr*)&addr, addrLen) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, (sockaddr*)&addr, &addrLen) != 0) {
		perror("listener");
		return 2;
	}

	int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (client < 0) {
		perror("socket");
		return 2;
	}
	if (connect(client, (sockaddr*)&addr, addrLen) != 0) {
		if (errno != EINPROGRESS) {
			perror("connect");
			return 2;
		}
		pollfd pfd = { client, POLLOUT, 0 };
		if (poll(&pfd, 1, 5000) != 1) {
			fprintf(stderr, "connect did not complete\n");
			return 2;
		}
	}

	int server = accept4(listener, NULL, NULL, SOCK_NONBLOCK);
	if (server < 0) {
		perror("accept4");
		return 2;
	}

	check_recv(client, "socket(SOCK_NONBLOCK)");
	check_recv(server, "accept4(SOCK_NONBLOCK)");

	close(server);
	close(client);
	close(listener);

	if (sFailures == 0)
		printf("all passed\n");
	return sFailures == 0 ? 0 : 1;
}
