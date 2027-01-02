/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


#define kThreads 4
#define kIterations 200


struct worker_args {
	uint16_t port;
	long completed;
	int failed;
};


/*
 * Concurrent loopback connect+SO_LINGER RST stress test against a listening
 * socket. Note: single-interface loopback packets serialize under
 * deliver_lock, so the _ListenReceive() cross-thread RST race only triggers
 * when SYN and RST arrive concurrently on two different interfaces; this
 * C89 test exercises rapid socket/connect/linger-close churn on loopback.
 */
static void*
rst_worker(void* arg)
{
	struct worker_args* args = (struct worker_args*)arg;
	struct sockaddr_in addr;
	struct linger lg;
	int i;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = args->port;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	lg.l_onoff = 1;
	lg.l_linger = 0;

	for (i = 0; i < kIterations; i++) {
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			args->failed++;
			continue;
		}
		if (setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) != 0)
			args->failed++;
		connect(fd, (struct sockaddr*)&addr, sizeof(addr));
		if (close(fd) != 0)
			args->failed++;
		args->completed++;
	}
	return NULL;
}


int
main(void)
{
	int listenFd;
	struct sockaddr_in addr;
	socklen_t len;
	struct worker_args args[kThreads];
	pthread_t threads[kThreads];
	int created = 0;
	int i;
	long totalCompleted = 0;
	int totalFailed = 0;

	listenFd = socket(AF_INET, SOCK_STREAM, 0);
	if (listenFd < 0) {
		perror("socket");
		return 1;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;

	if (bind(listenFd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
		perror("bind");
		close(listenFd);
		return 1;
	}

	len = sizeof(addr);
	if (getsockname(listenFd, (struct sockaddr*)&addr, &len) != 0) {
		perror("getsockname");
		close(listenFd);
		return 1;
	}

	if (listen(listenFd, 64) != 0) {
		perror("listen");
		close(listenFd);
		return 1;
	}

	for (i = 0; i < kThreads; i++) {
		args[i].port = addr.sin_port;
		args[i].completed = 0;
		args[i].failed = 0;
		if (pthread_create(&threads[i], NULL, rst_worker, &args[i]) != 0) {
			perror("pthread_create");
			totalFailed++;
			break;
		}
		created++;
	}

	for (i = 0; i < created; i++) {
		pthread_join(threads[i], NULL);
		totalCompleted += args[i].completed;
		totalFailed += args[i].failed;
	}

	close(listenFd);
	if (totalFailed != 0 || totalCompleted != kThreads * kIterations) {
		fprintf(stderr,
			"FAIL: tcp_listen_rst_race_test (completed=%ld failed=%d)\n",
			totalCompleted, totalFailed);
		return 1;
	}

	printf("PASS: tcp_listen_rst_race_test (%ld cycles)\n", totalCompleted);
	return 0;
}
