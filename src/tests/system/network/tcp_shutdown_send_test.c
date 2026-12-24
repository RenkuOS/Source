/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	After shutdown(SHUT_WR) or shutdown(SHUT_RDWR) of a connected TCP socket
	nothing more can be sent on it, so a thread that is blocked in send()
	because the send buffer is full must not stay there: it returns, with
	EPIPE once it has nothing more to report, as on Linux and the BSDs.
	The peer here never reads, so the buffer stays full and nothing else
	would wake the sender before its timeout. This must hold on the
	connecting and on the accepted side.
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


/* how long a blocked send() waits by itself: the test fails by then */
#define SEND_TIMEOUT	6

struct sender_args {
	int				socket;
	volatile long	sent;
	volatile int	returned;
	int				error;
	double			returnedAt;
};

static int sFailures = 0;


static double
now(void)
{
	struct timeval time;
	gettimeofday(&time, NULL);
	return time.tv_sec + time.tv_usec / 1e6;
}


static void
check(int ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static int
connected_pair(int* client, int* server)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	int listener;

	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0)
		return -1;
	if (bind(listener, (struct sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, (struct sockaddr*)&address, &length) != 0) {
		close(listener);
		return -1;
	}
	*client = socket(AF_INET, SOCK_STREAM, 0);
	if (*client < 0) {
		close(listener);
		return -1;
	}
	if (connect(*client, (struct sockaddr*)&address, sizeof(address)) != 0) {
		close(*client);
		close(listener);
		return -1;
	}
	*server = accept(listener, NULL, NULL);
	close(listener);
	if (*server < 0) {
		close(*client);
		return -1;
	}
	return 0;
}


/*!	Sends until send() fails: it blocks as soon as the buffers are full. */
static void*
sender(void* data)
{
	static char sBuffer[65536];
	struct sender_args* args = (struct sender_args*)data;
	struct timeval timeout;
	ssize_t result;

	timeout.tv_sec = SEND_TIMEOUT;
	timeout.tv_usec = 0;
	setsockopt(args->socket, SOL_SOCKET, SO_SNDTIMEO, &timeout,
		sizeof(timeout));

	for (;;) {
		result = send(args->socket, sBuffer, sizeof(sBuffer), 0);
		if (result < 0)
			break;
		args->sent += result;
	}

	args->error = errno;
	args->returnedAt = now();
	args->returned = 1;
	return NULL;
}


static void
test_wake(int acceptedSide, int how)
{
	char what[200];
	struct sender_args args;
	pthread_t thread;
	int client, server, sock;
	long sent;
	double start;
	int i;

	snprintf(what, sizeof(what), "%s side, %s: a thread blocked in send()",
		acceptedSide ? "accepted" : "connecting",
		how == SHUT_WR ? "SHUT_WR" : "SHUT_RDWR");

	if (connected_pair(&client, &server) != 0) {
		check(0, "set up a connected pair");
		return;
	}
	sock = acceptedSide ? server : client;

	memset(&args, 0, sizeof(args));
	args.socket = sock;
	if (pthread_create(&thread, NULL, sender, &args) != 0) {
		check(0, "start the sending thread");
		close(client);
		close(server);
		return;
	}

	/* blocked: nothing more got into the buffer for half a second */
	for (i = 0; i < 20; i++) {
		sent = args.sent;
		usleep(500000);
		if (sent == args.sent && sent > 0)
			break;
	}
	if (args.returned || i == 20) {
		check(0, "the sender blocks with a full buffer");
		shutdown(sock, SHUT_RDWR);
		close(acceptedSide ? client : server);
		pthread_join(thread, NULL);
		close(sock);
		return;
	}

	start = now();
	shutdown(sock, how);
	pthread_join(thread, NULL);

	snprintf(what + strlen(what), sizeof(what) - strlen(what),
		" returns EPIPE (%s after %.2f s, %ld bytes queued)",
		strerror(args.error), args.returnedAt - start, args.sent);
	check(args.returnedAt - start < SEND_TIMEOUT / 3.0 && args.error == EPIPE,
		what);

	close(client);
	close(server);
}


int
main(void)
{
	signal(SIGPIPE, SIG_IGN);

	test_wake(0, SHUT_WR);
	test_wake(0, SHUT_RDWR);
	test_wake(1, SHUT_WR);
	test_wake(1, SHUT_RDWR);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
