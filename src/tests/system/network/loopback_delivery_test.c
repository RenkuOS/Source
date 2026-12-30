/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Tests that packets over the loopback interface arrive complete and in order,
	while several threads, some of low priority, send at the same time. Also
	prints how long a packet takes.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <OS.h>


#define PAIRS			8
#define STREAM_ROUNDS	3000
#define DATAGRAMS		20000
#define WINDOW			32
#define LATENCY_ROUNDS	20000


static int32 sFailures;


static void
fail(const char* what)
{
	printf("FAILED: %s (%s)\n", what, strerror(errno));
	atomic_add(&sFailures, 1);
}


static int
bound_socket(int type, struct sockaddr_in* address)
{
	socklen_t length = sizeof(*address);
	struct timeval timeout = { 20, 0 };
	int fd = socket(AF_INET, type, 0);

	memset(address, 0, sizeof(*address));
	address->sin_family = AF_INET;
	address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr*)address, length) != 0
		|| getsockname(fd, (struct sockaddr*)address, &length) != 0) {
		fail("bind");
		exit(1);
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	return fd;
}


static void
stream_pair(int fds[2])
{
	struct sockaddr_in address;
	struct timeval timeout = { 20, 0 };
	int one = 1;
	int i;
	int listener = bound_socket(SOCK_STREAM, &address);

	/* one thread does both, so nothing may wait for this very thread */
	fds[0] = socket(AF_INET, SOCK_STREAM, 0);
	if (listen(listener, 1) != 0
		|| connect(fds[0], (struct sockaddr*)&address, sizeof(address)) != 0
		|| (fds[1] = accept(listener, NULL, NULL)) < 0) {
		fail("connect");
		exit(1);
	}
	close(listener);

	for (i = 0; i < 2; i++) {
		setsockopt(fds[i], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(fds[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	}
}


static ssize_t
receive_all(int fd, void* buffer, size_t size)
{
	size_t done = 0;
	while (done < size) {
		ssize_t bytes = recv(fd, (char*)buffer + done, size - done, 0);
		if (bytes <= 0)
			return bytes;
		done += bytes;
	}
	return done;
}


static void*
echo_thread(void* data)
{
	int fd = *(int*)data;
	char buffer[4096];
	ssize_t bytes;

	while ((bytes = recv(fd, buffer, sizeof(buffer), 0)) > 0) {
		if (send(fd, buffer, bytes, 0) != bytes) {
			fail("send in the echo thread");
			break;
		}
	}
	shutdown(fd, SHUT_WR);
	return NULL;
}


/*!	Sends blocks of different sizes to a thread that returns them. */
static void*
stream_thread(void* data)
{
	const int index = (int)(addr_t)data;
	unsigned char out[4000];
	unsigned char in[4000];
	pthread_t echo;
	int fds[2];
	int i, k;

	if (index % 4 == 3)
		set_thread_priority(find_thread(NULL), B_LOW_PRIORITY);

	stream_pair(fds);
	pthread_create(&echo, NULL, echo_thread, &fds[1]);

	for (i = 0; i < STREAM_ROUNDS; i++) {
		const int size = 1 + (i * 37 + index) % (int)sizeof(out);
		for (k = 0; k < size; k++)
			out[k] = (unsigned char)(i + k + index);
		if (send(fds[0], out, size, 0) != size
			|| receive_all(fds[0], in, size) != size) {
			fail("a block got lost");
			break;
		}
		if (memcmp(in, out, size) != 0) {
			fail("a block has changed");
			break;
		}
	}

	shutdown(fds[0], SHUT_WR);
	if (recv(fds[0], in, 1, 0) != 0)
		fail("the end of the connection");
	pthread_join(echo, NULL);
	close(fds[0]);
	close(fds[1]);
	return NULL;
}


/*!	Sends numbered datagrams, and reads them after each window. */
static void*
datagram_thread(void* data)
{
	struct sockaddr_in address;
	int receiver = bound_socket(SOCK_DGRAM, &address);
	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	int next = 0;
	int i, number;

	(void)data;
	for (i = 0; i < DATAGRAMS; i++) {
		if (sendto(sender, &i, sizeof(i), 0, (struct sockaddr*)&address,
				sizeof(address)) != sizeof(i)) {
			fail("sendto");
			break;
		}
		if ((i + 1) % WINDOW != 0)
			continue;
		while (next <= i) {
			if (recv(receiver, &number, sizeof(number), 0) != sizeof(number)) {
				fail("a datagram got lost");
				goto out;
			}
			if (number != next) {
				fail("datagrams in the wrong order");
				goto out;
			}
			next++;
		}
	}

out:
	close(receiver);
	close(sender);
	return NULL;
}


static void
latency(void)
{
	bigtime_t start;
	pthread_t echo;
	char byte = 0;
	int fds[2];
	int i;

	stream_pair(fds);
	start = system_time();
	for (i = 0; i < LATENCY_ROUNDS; i++) {
		if (send(fds[0], &byte, 1, 0) != 1 || recv(fds[1], &byte, 1, 0) != 1)
			fail("sending a byte");
	}
	printf("one way, same thread: %.2f us\n",
		(double)(system_time() - start) / LATENCY_ROUNDS);

	pthread_create(&echo, NULL, echo_thread, &fds[1]);
	start = system_time();
	for (i = 0; i < LATENCY_ROUNDS; i++) {
		if (send(fds[0], &byte, 1, 0) != 1 || recv(fds[0], &byte, 1, 0) != 1)
			fail("sending a byte there and back");
	}
	printf("there and back, two threads: %.2f us\n",
		(double)(system_time() - start) / LATENCY_ROUNDS);

	shutdown(fds[0], SHUT_WR);
	pthread_join(echo, NULL);
	close(fds[0]);
	close(fds[1]);
}


int
main(void)
{
	pthread_t threads[2 * PAIRS];
	int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	latency();

	for (i = 0; i < PAIRS; i++) {
		pthread_create(&threads[2 * i], NULL, stream_thread,
			(void*)(addr_t)i);
		pthread_create(&threads[2 * i + 1], NULL, datagram_thread, NULL);
	}
	for (i = 0; i < 2 * PAIRS; i++)
		pthread_join(threads[i], NULL);

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILED");
	return sFailures != 0;
}
