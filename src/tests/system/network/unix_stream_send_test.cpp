/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	AF_UNIX stream sockets: a blocking send() of more than the socket buffer
	holds returns only once all of it is sent, as POSIX asks of a blocking
	send() on a stream socket (Linux and the BSDs do so). After the peer has
	closed, send() fails with EPIPE (on a socketpair and on an accepted
	socket) and shutdown() with ENOTCONN.
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>


static const size_t kSendSize = 4 * 1024 * 1024;

static int sFailures;


struct reader_args {
	int		socket;
	size_t	received;
	bool	matches;
};


static uint8_t
pattern(size_t offset)
{
	return (uint8_t)(offset * 7 + (offset >> 12));
}


static void*
reader(void* data)
{
	reader_args* args = (reader_args*)data;
	args->received = 0;
	args->matches = true;

	static uint8_t buffer[65536];
	while (args->received < kSendSize) {
		ssize_t bytes = recv(args->socket, buffer, sizeof(buffer), 0);
		if (bytes <= 0)
			break;
		for (ssize_t i = 0; i < bytes; i++) {
			if (buffer[i] != pattern(args->received + i))
				args->matches = false;
		}
		args->received += bytes;
		// Read slowly at first, so that the sender has to wait for room.
		if (args->received < kSendSize / 8)
			usleep(1000);
	}
	return NULL;
}


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
test_large_send()
{
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
		check(false, "socketpair()");
		return;
	}

	uint8_t* data = (uint8_t*)malloc(kSendSize);
	for (size_t i = 0; i < kSendSize; i++)
		data[i] = pattern(i);

	reader_args args = { pair[1], 0, false };
	pthread_t thread;
	pthread_create(&thread, NULL, reader, &args);

	ssize_t sent = send(pair[0], data, kSendSize, 0);
	// If send() returned early, the reader would wait for the rest forever.
	close(pair[0]);
	pthread_join(thread, NULL);

	char what[128];
	snprintf(what, sizeof(what), "blocking send() of %zu bytes returned %zd",
		kSendSize, sent);
	check(sent == (ssize_t)kSendSize, what);
	snprintf(what, sizeof(what), "the reader got %zu bytes, %s", args.received,
		args.matches ? "all as sent" : "NOT as sent");
	check(args.received == kSendSize && args.matches, what);

	free(data);
	close(pair[1]);
}


static void
check_closed_peer(int sock, const char* kind)
{
	char what[128];
	errno = 0;
	ssize_t sent = send(sock, "x", 1, 0);
	int error = errno;
	snprintf(what, sizeof(what), "%s: send() after the peer closed: %zd, %s "
		"(want EPIPE)", kind, sent, strerror(error));
	check(sent == -1 && error == EPIPE, what);

	errno = 0;
	int result = shutdown(sock, SHUT_RDWR);
	error = errno;
	snprintf(what, sizeof(what), "%s: shutdown() after the peer closed: %d, "
		"%s (want ENOTCONN)", kind, result, strerror(error));
	check(result == -1 && error == ENOTCONN, what);
}


static void
test_socketpair_closed_peer()
{
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
		check(false, "socketpair()");
		return;
	}
	close(pair[1]);
	check_closed_peer(pair[0], "socketpair");
	close(pair[0]);
}


static void
test_accepted_closed_peer()
{
	struct sockaddr_un address;
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	snprintf(address.sun_path, sizeof(address.sun_path),
		"/tmp/unix_stream_send_test.%d", (int)getpid());
	unlink(address.sun_path);

	int listener = socket(AF_UNIX, SOCK_STREAM, 0);
	if (bind(listener, (struct sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 1) != 0) {
		check(false, "bind()/listen()");
		close(listener);
		return;
	}
	int client = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(client, (struct sockaddr*)&address, sizeof(address)) != 0) {
		check(false, "connect()");
		close(client);
		close(listener);
		unlink(address.sun_path);
		return;
	}
	int accepted = accept(listener, NULL, NULL);
	if (accepted < 0) {
		check(false, "accept()");
	} else {
		close(client);
		check_closed_peer(accepted, "accepted socket");
		close(accepted);
	}
	close(listener);
	unlink(address.sun_path);
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	// EPIPE is what is checked, not SIGPIPE.
	signal(SIGPIPE, SIG_IGN);

	test_large_send();
	test_socketpair_closed_peer();
	test_accepted_closed_peer();

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
