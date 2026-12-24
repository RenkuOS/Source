/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Joining a thread must not interrupt the syscall that thread is in.
 * wait_for_thread() used to resume the thread it waits for unconditionally,
 * and resuming a thread that isn't suspended makes the next wait in its
 * current syscall fail with B_INTERRUPTED, without syscall restart.
 *
 * A thread writes a block larger than the pipe's buffer, so it has to wait
 * for the reader several times within one write(). The main thread joins it
 * while it waits. The next wait in that write() was interrupted, and write()
 * returned early, or failed with EINTR. No signal handlers are installed and
 * no signals are sent, so the write has to complete.
 */


#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define ROUNDS		10
#define BLOCK_SIZE	(1024 * 1024)
#define CHUNK_SIZE	4096


static int sPipe[2];
static char sBlock[BLOCK_SIZE];


static void*
writer(void* arg)
{
	ssize_t written = write(sPipe[1], sBlock, BLOCK_SIZE);
	if (written < 0)
		return (void*)(intptr_t)errno;
	if (written != BLOCK_SIZE) {
		fprintf(stderr, "short write: %zd of %d bytes\n", written,
			BLOCK_SIZE);
		return (void*)(intptr_t)EIO;
	}
	return NULL;
}


static void*
reader(void* arg)
{
	// give the main thread time to block in pthread_join()
	usleep(50000);

	char buffer[CHUNK_SIZE];
	size_t total = 0;
	while (total < BLOCK_SIZE) {
		ssize_t bytesRead = read(sPipe[0], buffer, sizeof(buffer));
		if (bytesRead < 0) {
			if (errno == EINTR)
				continue;
			return (void*)(intptr_t)errno;
		}
		if (bytesRead == 0)
			break;
		total += bytesRead;
	}

	if (total != BLOCK_SIZE)
		return (void*)(intptr_t)EIO;
	return NULL;
}


static int
check(const char* what, int round, void* result)
{
	if (result == NULL)
		return 0;

	fprintf(stderr, "round %d: %s failed: %s\n", round, what,
		strerror((int)(intptr_t)result));
	return 1;
}


int
main()
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	alarm(60);

	int failures = 0;
	for (int i = 0; i < ROUNDS; i++) {
		if (pipe(sPipe) != 0) {
			perror("pipe");
			return 1;
		}

		pthread_t writerThread;
		pthread_t readerThread;
		if (pthread_create(&writerThread, NULL, writer, NULL) != 0
			|| pthread_create(&readerThread, NULL, reader, NULL) != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return 1;
		}

		void* result;
		pthread_join(writerThread, &result);
		failures += check("write() in the joined thread", i, result);
		// let the reader finish, should the write have been cut short
		close(sPipe[1]);
		pthread_join(readerThread, &result);
		failures += check("read()", i, result);

		close(sPipe[0]);
	}

	if (failures != 0) {
		printf("%d failures in %d rounds\n", failures, ROUNDS);
		return 1;
	}

	printf("all ok\n");
	return 0;
}
