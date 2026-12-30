/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Bulk transfers over the loopback must never stall. A child process
	sends a few MiB per connection in 32 KiB send()s, each after a poll()
	for POLLOUT (as CUPS's ipp backend does); the parent poll()s for
	POLLIN and recv()s in small pieces, so the receive window keeps
	closing and reopening. Both ends use TCP_NODELAY.

	The test fails when the receiver has nothing to read for 10 seconds.
	Over [::1] (MTU 65536) a full-sized TCP segment makes a 65536-byte
	packet, which IPv6 refused to send with EMSGSIZE because it counted its
	own 40-byte header against the 16-bit payload length. TCP had nothing
	in flight and no timer left after the failed send, so the connection
	stalled for good, usually within the first one or two connections.

	A UDP datagram that fills a whole 65536-byte packet on [::1] (65488
	bytes of data) checks the same limit directly.

	usage: tcp_loopback_stall_test [-4|-6] [connections] [MiB] [recv size]
	Without -4 or -6 both IPv6 and IPv4 are tested.
*/


#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


static const int kStallTimeout = 10000;
	// milliseconds without anything to receive

static int sConnections = 100;
static long sSize = 4L * 1024 * 1024;
static int sReceiveSize = 4096;


static void
sender(const struct sockaddr* address, socklen_t addressLength)
{
	static char buffer[32768];
	int i;

	for (i = 0; i < sConnections; i++) {
		int fd = socket(address->sa_family, SOCK_STREAM, 0);
		int one = 1;
		long sent = 0;

		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		if (connect(fd, address, addressLength) < 0) {
			perror("connect");
			_exit(1);
		}

		while (sent < sSize) {
			struct pollfd pollFD = { fd, POLLOUT, 0 };
			size_t length = sSize - sent > (long)sizeof(buffer)
				? sizeof(buffer) : (size_t)(sSize - sent);
			char* data = buffer;

			if (poll(&pollFD, 1, -1) < 0 && errno != EINTR) {
				perror("poll");
				_exit(1);
			}

			while (length > 0) {
				ssize_t bytes = send(fd, data, length, 0);
				if (bytes < 0) {
					if (errno == EINTR)
						continue;
					perror("send");
					_exit(1);
				}
				data += bytes;
				length -= bytes;
				sent += bytes;
			}
		}
		close(fd);
	}
	_exit(0);
}


/*!	Called when nothing happened for kStallTimeout. If the sender is gone,
	that is the real failure (connect() or send() failed, say), not a stall.
	Returns true if it was reported.
*/
static bool
report_sender_exit(const char* name, pid_t child, int connection,
	long received)
{
	int status;
	if (waitpid(child, &status, WNOHANG) != child)
		return false;

	printf("%s: FAIL: connection %d: the sender exited early (%s %d) at "
		"%ld of %ld bytes\n", name, connection,
		WIFEXITED(status) ? "exit status" : "signal",
		WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status),
		received, sSize);
	return true;
}


static int
run(int family)
{
	const char* name = family == AF_INET6 ? "IPv6" : "IPv4";
	struct sockaddr_storage address;
	socklen_t addressLength;
	int listenSocket;
	pid_t child;
	int i;

	memset(&address, 0, sizeof(address));
	if (family == AF_INET6) {
		struct sockaddr_in6* address6 = (struct sockaddr_in6*)&address;
		address6->sin6_family = AF_INET6;
		address6->sin6_addr = in6addr_loopback;
		addressLength = sizeof(*address6);
	} else {
		struct sockaddr_in* address4 = (struct sockaddr_in*)&address;
		address4->sin_family = AF_INET;
		address4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addressLength = sizeof(*address4);
	}
#ifdef __HAIKU__
	address.ss_len = addressLength;
#endif

	listenSocket = socket(family, SOCK_STREAM, 0);
	if (listenSocket < 0
		|| bind(listenSocket, (struct sockaddr*)&address, addressLength) < 0
		|| listen(listenSocket, 5) < 0
		|| getsockname(listenSocket, (struct sockaddr*)&address,
			&addressLength) < 0) {
		printf("%s: cannot listen: %s\n", name, strerror(errno));
		return 1;
	}

	child = fork();
	if (child < 0) {
		perror("fork");
		return 1;
	}
	if (child == 0) {
		close(listenSocket);
		sender((struct sockaddr*)&address, addressLength);
	}

	for (i = 0; i < sConnections; i++) {
		struct pollfd listenFD = { listenSocket, POLLIN, 0 };
		int one = 1;
		long received = 0;
		static char buffer[32768];
		int fd;

		// don't wait forever for a sender that never connects
		if (poll(&listenFD, 1, kStallTimeout) == 0) {
			if (!report_sender_exit(name, child, i, 0)) {
				printf("%s: FAIL: connection %d was not made\n", name, i);
				kill(child, SIGKILL);
				waitpid(child, NULL, 0);
			}
			return 1;
		}

		fd = accept(listenSocket, NULL, NULL);
		if (fd < 0) {
			printf("%s: accept: %s\n", name, strerror(errno));
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
			return 1;
		}
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		while (received < sSize) {
			struct pollfd pollFD = { fd, POLLIN, 0 };
			ssize_t bytes;
			int result = poll(&pollFD, 1, kStallTimeout);
			if (result < 0 && errno == EINTR)
				continue;
			if (result == 0) {
				if (report_sender_exit(name, child, i, received))
					return 1;
				printf("%s: FAIL: connection %d stalled at %ld of %ld "
					"bytes\n", name, i, received, sSize);
				kill(child, SIGKILL);
				waitpid(child, NULL, 0);
				return 1;
			}

			bytes = recv(fd, buffer, sReceiveSize, 0);
			if (bytes <= 0) {
				printf("%s: FAIL: connection %d: recv() returned %zd (%s) "
					"at %ld bytes\n", name, i, bytes,
					bytes < 0 ? strerror(errno) : "end of stream", received);
				kill(child, SIGKILL);
				waitpid(child, NULL, 0);
				return 1;
			}
			received += bytes;
		}
		close(fd);
	}

	close(listenSocket);
	{
		int status;
		waitpid(child, &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("%s: FAIL: sender failed\n", name);
			return 1;
		}
	}

	printf("%s: ok, %d connections of %ld bytes\n", name, sConnections,
		sSize);
	return 0;
}


static int
udp6_full_packet()
{
	// 65536 (the loopback MTU) - 40 (IPv6 header) - 8 (UDP header)
	static char sendBuffer[65488];
	static char receiveBuffer[65536];
	struct sockaddr_in6 address;
	socklen_t addressLength = sizeof(address);
	int bufferSize = 256 * 1024;
	struct pollfd pollFD;
	ssize_t bytes;
	int fd;

	memset(&address, 0, sizeof(address));
	address.sin6_family = AF_INET6;
	address.sin6_addr = in6addr_loopback;
#ifdef __HAIKU__
	address.sin6_len = sizeof(address);
#endif

	fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (fd < 0 || bind(fd, (struct sockaddr*)&address, sizeof(address)) < 0
		|| getsockname(fd, (struct sockaddr*)&address, &addressLength) < 0) {
		printf("UDP/IPv6: cannot bind: %s\n", strerror(errno));
		return 1;
	}
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufferSize, sizeof(bufferSize));
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufferSize, sizeof(bufferSize));

	memset(sendBuffer, 0x5a, sizeof(sendBuffer));
	if (sendto(fd, sendBuffer, sizeof(sendBuffer), 0,
			(struct sockaddr*)&address, addressLength) < 0) {
		printf("UDP/IPv6: FAIL: sendto() of %zu bytes: %s\n",
			sizeof(sendBuffer), strerror(errno));
		close(fd);
		return 1;
	}

	pollFD.fd = fd;
	pollFD.events = POLLIN;
	pollFD.revents = 0;
	if (poll(&pollFD, 1, 5000) <= 0) {
		printf("UDP/IPv6: FAIL: the datagram did not arrive\n");
		close(fd);
		return 1;
	}
	bytes = recv(fd, receiveBuffer, sizeof(receiveBuffer), 0);
	close(fd);
	if (bytes != (ssize_t)sizeof(sendBuffer)
		|| memcmp(sendBuffer, receiveBuffer, sizeof(sendBuffer)) != 0) {
		printf("UDP/IPv6: FAIL: received %zd bytes instead of %zu\n", bytes,
			sizeof(sendBuffer));
		return 1;
	}

	printf("UDP/IPv6: ok, a %zu-byte datagram\n", sizeof(sendBuffer));
	return 0;
}


int
main(int argc, char** argv)
{
	int families = 0;
	int failures = 0;
	int i = 1;

	if (i < argc && strcmp(argv[i], "-4") == 0) {
		families = 4;
		i++;
	} else if (i < argc && strcmp(argv[i], "-6") == 0) {
		families = 6;
		i++;
	}
	if (i < argc)
		sConnections = atoi(argv[i++]);
	if (i < argc)
		sSize = atol(argv[i++]) * 1024 * 1024;
	if (i < argc)
		sReceiveSize = atoi(argv[i++]);
	if (sConnections <= 0 || sSize <= 0 || sReceiveSize <= 0
		|| sReceiveSize > 32768) {
		fprintf(stderr, "usage: %s [-4|-6] [connections] [MiB] "
			"[recv size <= 32768]\n", argv[0]);
		return 2;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (families != 4) {
		failures += udp6_full_packet();
		failures += run(AF_INET6);
	}
	if (families != 6)
		failures += run(AF_INET);

	return failures != 0 ? 1 : 0;
}
