/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Several threads bind the same sockets, directly and by sending or
	connecting, while the sockets are replaced. The address of a bound socket
	used to change this way although the protocols had it in their hash tables,
	which ended in a kernel panic within seconds.
*/


#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <OS.h>


#define SOCKETS		4
#define THREADS		8


static int sSockets[SOCKETS];
static int32 sStop;
static int32 sBound;
static int32 sSent;


static int
create_socket(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	return fd;
}


static void*
race_thread(void* data)
{
	unsigned int seed = (unsigned int)(addr_t)data;
	struct sockaddr_in address;
	char byte = 0;

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	while (atomic_get(&sStop) == 0) {
		int fd = sSockets[rand_r(&seed) % SOCKETS];
		address.sin_port = htons(20000 + rand_r(&seed) % 100);

		switch (rand_r(&seed) % 4) {
			case 0:
				if (bind(fd, (struct sockaddr*)&address, sizeof(address)) == 0)
					atomic_add(&sBound, 1);
				break;
			case 1:
				connect(fd, (struct sockaddr*)&address, sizeof(address));
				break;
			case 2:
				if (sendto(fd, &byte, 1, 0, (struct sockaddr*)&address,
						sizeof(address)) == 1)
					atomic_add(&sSent, 1);
				break;
			case 3:
			{
				int newSocket = create_socket();
				dup2(newSocket, fd);
				close(newSocket);
				break;
			}
		}
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	pthread_t threads[THREADS];
	int seconds = argc > 1 ? atoi(argv[1]) : 15;
	int i, ok;

	for (i = 0; i < SOCKETS; i++)
		sSockets[i] = create_socket();
	for (i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, race_thread,
				(void*)(addr_t)(i + 1)) != 0) {
			fprintf(stderr, "creating threads failed\n");
			return 1;
		}
	}

	sleep(seconds);
	atomic_set(&sStop, 1);
	for (i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);

	ok = sBound > 0 && sSent > 0;
	printf("%s: bound %d times, sent %d datagrams\n", ok ? "passed" : "FAILED",
		(int)sBound, (int)sSent);
	return ok ? 0 : 1;
}
