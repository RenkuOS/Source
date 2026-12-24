/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	After shutdown(SHUT_RD) or shutdown(SHUT_RDWR) of a connected TCP socket,
	reading it gives the end of the stream at once, as on Linux and the BSDs:
	a thread waiting for it in select() or poll() wakes up, one blocked in
	recv() returns 0, and a later select() reports it readable right away.
	This must hold on the connecting and on the accepted side, while the peer
	keeps its end open. BSocketMessenger relies on it to stop its reader
	thread.
*/


#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static bool
connected_pair(int& client, int& server)
{
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0)
		return false;
	if (bind(listener, (sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		close(listener);
		return false;
	}
	client = socket(AF_INET, SOCK_STREAM, 0);
	if (client < 0) {
		close(listener);
		return false;
	}
	if (connect(client, (sockaddr*)&address, sizeof(address)) != 0) {
		close(client);
		close(listener);
		return false;
	}
	server = accept(listener, NULL, NULL);
	close(listener);
	if (server < 0) {
		close(client);
		return false;
	}
	return true;
}


enum wait_kind {
	WAIT_SELECT,
	WAIT_POLL,
	WAIT_RECV
};


struct waiter_args {
	int			socket;
	wait_kind	kind;
	int			result;
};


static void*
waiter(void* data)
{
	waiter_args* args = (waiter_args*)data;
	if (args->kind == WAIT_SELECT) {
		fd_set set;
		FD_ZERO(&set);
		FD_SET(args->socket, &set);
		struct timeval timeout = { 3, 0 };
		args->result = select(args->socket + 1, &set, NULL, NULL, &timeout);
	} else if (args->kind == WAIT_POLL) {
		struct pollfd pollFD = { args->socket, POLLIN, 0 };
		args->result = poll(&pollFD, 1, 3000);
	} else {
		struct timeval timeout = { 3, 0 };
		setsockopt(args->socket, SOL_SOCKET, SO_RCVTIMEO, &timeout,
			sizeof(timeout));
		char buffer[16];
		args->result = recv(args->socket, buffer, sizeof(buffer), 0);
	}
	return NULL;
}


static void
test_wake(bool acceptedSide, int how, wait_kind kind)
{
	static const char* kKinds[] = { "select()", "poll()", "recv()" };
	char what[160];
	snprintf(what, sizeof(what), "%s side, %s: a thread waiting in %s",
		acceptedSide ? "accepted" : "connecting",
		how == SHUT_RD ? "SHUT_RD" : "SHUT_RDWR", kKinds[kind]);

	int client, server;
	if (!connected_pair(client, server)) {
		check(false, "set up a connected pair");
		return;
	}
	int sock = acceptedSide ? server : client;

	waiter_args args = { sock, kind, -2 };
	pthread_t thread;
	if (pthread_create(&thread, NULL, waiter, &args) != 0) {
		check(false, "start the waiting thread");
		close(client);
		close(server);
		return;
	}
	usleep(200000);

	struct timeval start, end;
	gettimeofday(&start, NULL);
	shutdown(sock, how);
	pthread_join(thread, NULL);
	gettimeofday(&end, NULL);
	double seconds = (end.tv_sec - start.tv_sec)
		+ (end.tv_usec - start.tv_usec) / 1e6;

	// select() and poll() return 1 (readable), recv() returns 0 (end).
	bool woken = seconds < 2 && args.result == (kind == WAIT_RECV ? 0 : 1);
	snprintf(what + strlen(what), sizeof(what) - strlen(what),
		" wakes up (returned %d after %.2f s)", args.result, seconds);
	check(woken, what);

	// A later select() must not block either.
	fd_set set;
	FD_ZERO(&set);
	FD_SET(sock, &set);
	struct timeval timeout = { 1, 0 };
	if (kind == WAIT_SELECT) {
		check(select(sock + 1, &set, NULL, NULL, &timeout) == 1,
			"  and a later select() reports it readable at once");
	}

	close(client);
	close(server);
}


int
main()
{
	const int hows[] = { SHUT_RD, SHUT_RDWR };
	for (int side = 0; side < 2; side++) {
		for (int how = 0; how < 2; how++) {
			test_wake(side == 1, hows[how], WAIT_SELECT);
			test_wake(side == 1, hows[how], WAIT_POLL);
			test_wake(side == 1, hows[how], WAIT_RECV);
		}
	}

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
