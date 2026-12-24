/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A recv() that is blocked when the peer resets the connection must
	return: first whatever data was still queued, then ECONNRESET. Before
	the fix the reader was woken, found the endpoint CLOSED with nothing
	queued, and went back to sleep for good -- pkgman hung forever in its
	HTTP thread when a server reset a download.
*/


#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const int kPartialSize = 100;
static int sFailures = 0;


struct ReadResult {
	int		client;
	int		flags;
	ssize_t	first;
	int		firstError;
	ssize_t	second;
	int		secondError;
	bool	done;
};


static void
connected_pair(int& client, int& server)
{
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
		exit(2);
	}

	client = socket(AF_INET, SOCK_STREAM, 0);
	if (client < 0 || connect(client, (sockaddr*)&addr, addrLen) != 0) {
		perror("connect");
		exit(2);
	}

	server = accept(listener, NULL, NULL);
	if (server < 0) {
		perror("accept");
		exit(2);
	}
	close(listener);
}


static void
reset(int fd)
{
	linger value = { 1, 0 };
	if (setsockopt(fd, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) != 0)
		perror("SO_LINGER");
	close(fd);
}


static void*
reader(void* data)
{
	ReadResult* result = (ReadResult*)data;
	char buffer[4096];

	result->first = recv(result->client, buffer, sizeof(buffer),
		result->flags);
	result->firstError = result->first < 0 ? errno : 0;
	result->second = recv(result->client, buffer, sizeof(buffer), 0);
	result->secondError = result->second < 0 ? errno : 0;
	result->done = true;
	return NULL;
}


static void
check(const char* arm, const char* what, ssize_t got, int gotError,
	ssize_t expected, int expectedError)
{
	if (got == expected && gotError == expectedError) {
		printf("ok   %s: %s = %zd (%s)\n", arm, what, got,
			strerror(gotError));
		return;
	}
	printf("FAIL %s: %s = %zd (%s), expected %zd (%s)\n", arm, what, got,
		strerror(gotError), expected, strerror(expectedError));
	sFailures++;
}


/*!	The reader blocks in recv() (with \a flags), the server sends
	\a sendFirst bytes and then resets the connection.
*/
static void
run(const char* arm, int flags, int sendFirst, ssize_t expectedFirst,
	int expectedFirstError)
{
	int client, server;
	connected_pair(client, server);

	ReadResult result = { client, flags, 0, 0, 0, 0, false };
	pthread_t thread;
	if (pthread_create(&thread, NULL, reader, &result) != 0) {
		perror("pthread_create");
		exit(2);
	}

	// let the reader block first
	usleep(300000);
	if (sendFirst > 0) {
		char data[kPartialSize];
		memset(data, 'x', sizeof(data));
		if (send(server, data, sendFirst, 0) != sendFirst)
			perror("send");
		usleep(100000);
	}
	reset(server);

	for (int i = 0; i < 50 && !result.done; i++)
		usleep(100000);

	if (!result.done) {
		printf("FAIL %s: recv() still blocked 5 s after the reset\n", arm);
		// the thread is stuck in the kernel; the process exit takes it down
		printf("1 failure\n");
		exit(1);
	}
	pthread_join(thread, NULL);

	check(arm, "first recv()", result.first, result.firstError,
		expectedFirst, expectedFirstError);
	check(arm, "second recv()", result.second, result.secondError, -1,
		ECONNRESET);
	close(client);
}


int
main()
{
	// blocked with nothing queued: the error, at once
	run("empty", 0, 0, -1, ECONNRESET);

	// MSG_WAITALL wants more than arrived: the partial data, then the error
	run("waitall", MSG_WAITALL, kPartialSize, kPartialSize, 0);

	if (sFailures != 0) {
		printf("%d failure(s)\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
