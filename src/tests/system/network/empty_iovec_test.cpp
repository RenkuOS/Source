/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * An empty I/O vector may have any base, NULL included: sendmsg() of an
 * empty datagram and writev() with an empty vector must work.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


int
main()
{
	int receiver = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	bind(receiver, (struct sockaddr*)&address, sizeof(address));
	getsockname(receiver, (struct sockaddr*)&address, &length);

	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	struct iovec vector = { NULL, 0 };
	struct msghdr message;
	memset(&message, 0, sizeof(message));
	message.msg_name = &address;
	message.msg_namelen = sizeof(address);
	message.msg_iov = &vector;
	message.msg_iovlen = 1;
	ssize_t bytes = sendmsg(sender, &message, 0);
	check(bytes == 0, "sendmsg() of an empty vector with a NULL base");

	char buffer[16];
	// loopback delivery is asynchronous: receive blocking, with a timeout
	struct timeval timeout = { 2, 0 };
	setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	bytes = recv(receiver, buffer, sizeof(buffer), 0);
	check(bytes == 0, "the empty datagram arrives");

	struct iovec vectors[2] = { { NULL, 0 }, { (void*)"ab", 2 } };
	int pipes[2];
	pipe(pipes);
	bytes = writev(pipes[1], vectors, 2);
	check(bytes == 2, "writev() with an empty vector with a NULL base");
	bytes = read(pipes[0], buffer, sizeof(buffer));
	check(bytes == 2 && memcmp(buffer, "ab", 2) == 0, "writev() wrote the data");

	struct iovec bad = { (void*)1, 1 };
	bytes = writev(pipes[1], &bad, 1);
	check(bytes < 0 && errno == EFAULT,
		"a non-empty vector with a bad base still fails with EFAULT");

	close(pipes[0]);
	close(pipes[1]);
	close(sender);
	close(receiver);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
