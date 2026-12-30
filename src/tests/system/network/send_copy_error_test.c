/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>


int
main(void)
{
	const size_t page = sysconf(_SC_PAGESIZE);
	char* data;
	int fd, failures = 0;
	struct sockaddr_in address = { 0 };
	socklen_t length = sizeof(address);
	size_t size;
	ssize_t result;

	data = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
		MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (data == MAP_FAILED || mprotect(data + page, page, PROT_NONE) != 0) {
		perror("map test pages");
		return 1;
	}

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(fd, (struct sockaddr*)&address, length) != 0
		|| getsockname(fd, (struct sockaddr*)&address, &length) != 0) {
		perror("bind test socket");
		return 1;
	}

	// Exercise both a contiguous copy and a fault after a full page.
	for (size = 1; size <= page + 1; size += page) {
		result = sendto(fd, data + page + 1 - size, size, 0,
			(struct sockaddr*)&address, length);
		if (result != -1 || errno != EFAULT) {
			fprintf(stderr, "%lu-byte send returned %ld, errno %d, expected "
				"EFAULT\n", (unsigned long)size, (long)result, errno);
			failures++;
		}
	}

	if (recv(fd, data, 1, MSG_DONTWAIT) != -1 || errno != EWOULDBLOCK) {
		fprintf(stderr, "unexpected datagram or receive error\n");
		return 1;
	}

	close(fd);
	munmap(data, 2 * page);
	if (failures != 0)
		return 1;
	puts("all checks passed");
	return 0;
}
