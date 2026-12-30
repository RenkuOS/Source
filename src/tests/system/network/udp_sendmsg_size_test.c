/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A datagram must be sent whole or not at all. sendmsg() compared only the
	first iovec with the size of the send buffer, and split a larger message
	into several datagrams.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>


int
main(void)
{
	static char data[2][1500];
	struct iovec vecs[2] = {{data[0], 1500}, {data[1], 1500}};
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	struct msghdr message;
	int size = 2048;
	int failures = 0;
	ssize_t bytes;

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr*)&address, length) != 0
		|| getsockname(fd, (struct sockaddr*)&address, &length) != 0
		|| setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) != 0) {
		perror("socket");
		return 2;
	}

	memset(&message, 0, sizeof(message));
	message.msg_name = &address;
	message.msg_namelen = length;
	message.msg_iov = vecs;
	message.msg_iovlen = 2;

	bytes = sendmsg(fd, &message, 0);
	if (bytes != -1 || errno != EMSGSIZE) {
		printf("FAIL: 3000 bytes with a buffer of 2048: %ld (%s)\n", (long)bytes,
			bytes < 0 ? strerror(errno) : "sent");
		failures++;
	}
	bytes = recv(fd, data[0], sizeof(data[0]), MSG_DONTWAIT);
	if (bytes != -1) {
		printf("FAIL: received a piece of %ld bytes\n", (long)bytes);
		failures++;
	}

	// One that fits still goes out as one datagram
	vecs[0].iov_len = vecs[1].iov_len = 700;
	bytes = sendmsg(fd, &message, 0);
	if (failures == 0 && (bytes != 1400
			|| recv(fd, data[0], sizeof(data[0]), 0) != 1400)) {
		printf("FAIL: 1400 bytes: %ld\n", (long)bytes);
		failures++;
	}

	if (failures == 0)
		printf("udp_sendmsg_size_test: all tests passed\n");
	return failures == 0 ? 0 : 1;
}
