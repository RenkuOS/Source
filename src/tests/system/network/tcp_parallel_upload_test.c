/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Many TCP connections that send to another machine at once must all keep
	moving. Each round opens a number of connections to a sink on the peer,
	one thread each, sends some MiB on every one of them, shuts its sending
	side down and waits for the sink to close, which the sink does after it
	has read everything. tcp_upload_sink.py next to this file is such a
	sink; any server that reads to the end of the stream and then closes
	will do.

		tcp_parallel_upload_test <peer> <port> [connections] [MiB]
			[rounds] [stall seconds] [round seconds]

	The defaults are 32 connections, 4 MiB each, ten rounds. For every
	round the test prints how long it took, the slowest connection, and the
	longest time any connection made no progress, that is neither got more
	data into its send buffer nor saw the sink close. It fails if a
	connection made no progress for longer than "stall seconds" (5 by
	default), or a round took longer than "round seconds" (40), after which
	the round is given up.

	This needs a peer, so it is not run by itself. On a link without loss
	a round takes a second or two.
*/


#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


#define MAX_CONNECTIONS	1024

struct connection {
	pthread_t	thread;
	int			fd;
	int			done;
		/* 1: the sink confirmed, -1: failed */
	int			error;
	long		sent;
	double		elapsed;
	double		longest_gap;
	double		last_progress;
		/* written by the thread, read by main() to see a stall while it
		   lasts; a stale value only makes the report a little late */
};

static struct sockaddr_storage sPeer;
static socklen_t sPeerLength;
static long sSize = 4L * 1024 * 1024;
static struct connection sConnections[MAX_CONNECTIONS];
static volatile int sGiveUp;


static double
now(void)
{
	struct timeval time;
	gettimeofday(&time, NULL);
	return time.tv_sec + time.tv_usec / 1000000.0;
}


static void
progress(struct connection* connection)
{
	double time = now();
	if (time - connection->last_progress > connection->longest_gap)
		connection->longest_gap = time - connection->last_progress;
	connection->last_progress = time;
}


static void*
upload(void* _connection)
{
	static char sBuffer[65536];
	struct connection* connection = (struct connection*)_connection;
	double start = now();
	struct timeval timeout;
	char byte;
	ssize_t result;

	connection->last_progress = start;

	/* a second at most in send() and recv(), to notice that the round has
	   been given up */
	timeout.tv_sec = 1;
	timeout.tv_usec = 0;
	setsockopt(connection->fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
		sizeof(timeout));
	setsockopt(connection->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
		sizeof(timeout));

	if (connect(connection->fd, (struct sockaddr*)&sPeer, sPeerLength) != 0) {
		connection->error = errno;
		connection->done = -1;
		return NULL;
	}
	progress(connection);

	while (connection->sent < sSize) {
		size_t length = sizeof(sBuffer);
		if ((long)length > sSize - connection->sent)
			length = sSize - connection->sent;

		result = send(connection->fd, sBuffer, length, 0);
		if (result < 0) {
			if (!sGiveUp && (errno == EINTR || errno == EAGAIN
					|| errno == EWOULDBLOCK || errno == ETIMEDOUT)) {
				continue;
			}
			connection->error = errno;
			connection->done = -1;
			return NULL;
		}
		connection->sent += result;
		progress(connection);
	}

	shutdown(connection->fd, SHUT_WR);

	/* the sink closes once it has read everything */
	do {
		result = recv(connection->fd, &byte, 1, 0);
	} while (result > 0 || (result < 0 && !sGiveUp && (errno == EINTR
		|| errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT)));
	if (result < 0) {
		connection->error = errno;
		connection->done = -1;
		return NULL;
	}

	progress(connection);
	connection->elapsed = now() - start;
	connection->done = 1;
	return NULL;
}


int
main(int argc, char** argv)
{
	int connections = 32;
	int rounds = 10;
	double stallLimit = 5;
	double roundLimit = 40;
	struct addrinfo hints;
	struct addrinfo* info;
	int failures = 0;
	int round, i;

	if (argc < 3) {
		fprintf(stderr, "usage: %s <peer> <port> [connections] [MiB] "
			"[rounds] [stall seconds] [round seconds]\n", argv[0]);
		return 2;
	}
	if (argc > 3)
		connections = atoi(argv[3]);
	if (argc > 4)
		sSize = atol(argv[4]) * 1024 * 1024;
	if (argc > 5)
		rounds = atoi(argv[5]);
	if (argc > 6)
		stallLimit = atof(argv[6]);
	if (argc > 7)
		roundLimit = atof(argv[7]);
	if (connections < 1 || connections > MAX_CONNECTIONS || sSize <= 0
		|| rounds < 1) {
		fprintf(stderr, "bad arguments\n");
		return 2;
	}

	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(argv[1], argv[2], &hints, &info) != 0) {
		fprintf(stderr, "cannot resolve %s port %s\n", argv[1], argv[2]);
		return 2;
	}
	memcpy(&sPeer, info->ai_addr, info->ai_addrlen);
	sPeerLength = info->ai_addrlen;
	freeaddrinfo(info);

	printf("%d connections, %ld bytes each, %d rounds, to %s port %s\n",
		connections, sSize, rounds, argv[1], argv[2]);

	for (round = 1; round <= rounds; round++) {
		double start = now();
		double slowest = 0;
		double longestGap = 0;
		int finished = 0;
		int failed = 0;
		int stalled = 0;
		int givenUp = 0;

		sGiveUp = 0;
		memset(sConnections, 0, sizeof(sConnections[0]) * connections);
		for (i = 0; i < connections; i++) {
			sConnections[i].fd = socket(sPeer.ss_family, SOCK_STREAM, 0);
			if (sConnections[i].fd < 0) {
				perror("socket");
				return 1;
			}
		}
		for (i = 0; i < connections; i++) {
			if (pthread_create(&sConnections[i].thread, NULL, upload,
					&sConnections[i]) != 0) {
				fprintf(stderr, "cannot start thread %d\n", i);
				return 1;
			}
		}

		for (;;) {
			int done = 0;
			for (i = 0; i < connections; i++) {
				if (sConnections[i].done != 0)
					done++;
			}
			if (done == connections)
				break;
			if (now() - start > roundLimit) {
				/* the threads that are still blocked see it within a
				   second */
				givenUp = 1;
				sGiveUp = 1;
				for (i = 0; i < connections; i++) {
					if (sConnections[i].done == 0) {
						double gap = now() - sConnections[i].last_progress;
						if (gap > sConnections[i].longest_gap)
							sConnections[i].longest_gap = gap;
					}
				}
				break;
			}
			usleep(10000);
		}

		for (i = 0; i < connections; i++) {
			struct connection* connection = &sConnections[i];
			pthread_join(connection->thread, NULL);
			close(connection->fd);

			if (connection->done == 1 && connection->sent == sSize) {
				finished++;
				if (connection->elapsed > slowest)
					slowest = connection->elapsed;
			} else {
				failed++;
				if (!givenUp) {
					printf("  connection %d: %s after %ld bytes\n", i,
						strerror(connection->error), connection->sent);
				}
			}
			if (connection->longest_gap > longestGap)
				longestGap = connection->longest_gap;
			if (connection->longest_gap > stallLimit)
				stalled++;
		}

		printf("round %d: %.2f s%s, %d of %d connections finished, slowest "
			"%.2f s, longest time without progress %.2f s, %d stalled\n",
			round, now() - start, givenUp ? " (given up)" : "", finished,
			connections, slowest, longestGap, stalled);
		fflush(stdout);

		if (givenUp || failed != 0 || stalled != 0)
			failures++;
	}

	printf("%s: %d of %d rounds failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, rounds);
	return failures == 0 ? 0 : 1;
}
