/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * SPDX-License-Identifier: MIT
 *
 * A connected UDP socket must receive the error for a closed local port.
 */


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


int
main(void)
{
	int receiver = socket(AF_INET, SOCK_DGRAM, 0);
	int sender, error;
	struct sockaddr_in address = { 0 };
	socklen_t length = sizeof(address);
	struct timeval timeout = { 2, 0 };
	char byte;
	ssize_t result;
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(receiver, (struct sockaddr*)&address, length) != 0
		|| getsockname(receiver, (struct sockaddr*)&address, &length) != 0) {
		perror("bind receiver");
		return 1;
	}

	sender = socket(AF_INET, SOCK_DGRAM, 0);
	if (connect(sender, (struct sockaddr*)&address, length) != 0
		|| setsockopt(sender, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0
		|| close(receiver) != 0 || send(sender, "a", 1, 0) != 1) {
		perror("send to closed port");
		return 1;
	}

	result = recv(sender, &byte, sizeof(byte), 0);
	error = errno;
	close(sender);
	if (result != -1 || error != ECONNREFUSED) {
		fprintf(stderr, "expected ECONNREFUSED, got %ld (%s)\n",
			(long)result, strerror(error));
		return 1;
	}
	puts("closed loopback port reported ECONNREFUSED");
	return 0;
}
