/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Checks NET_POLICY_SHUTDOWN: which connections the network/policy decider
	can cut. Opens loopback TCP connections (loopback is never asked about,
	so nothing needs answering), attaches as the decider and cuts them by
	port, address and team, over IPv4 and IPv6. Run as root, with no other
	decider (no firewall) attached. Exits 0 when every check passes, 1 when
	one fails, 2 when it cannot run.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <OS.h>

#include <net_policy.h>


extern status_t _kern_generic_syscall(const char* subsystem, uint32 function,
	void* buffer, size_t bufferSize);


static int sFailed = 0;
static int32 sLastCount = -1;


static void
check(bool ok, const char* what)
{
	if (ok)
		printf("ok  : %s\n", what);
	else {
		printf("FAIL: %s (the last cut counted %d)\n", what, (int)sLastCount);
		sFailed++;
	}
}


static status_t
cut(team_id team, int family, const char* address, int port, int32* _count)
{
	net_policy_shutdown request;
	memset(&request, 0, sizeof(request));
	request.team = team;
	request.count = -1;
	if (family == AF_INET) {
		struct sockaddr_in* peer = (struct sockaddr_in*)&request.peer;
		peer->sin_len = sizeof(*peer);
		peer->sin_family = AF_INET;
		peer->sin_port = htons(port);
		inet_pton(AF_INET, address, &peer->sin_addr);
	} else {
		struct sockaddr_in6* peer = (struct sockaddr_in6*)&request.peer;
		peer->sin6_len = sizeof(*peer);
		peer->sin6_family = AF_INET6;
		peer->sin6_port = htons(port);
		inet_pton(AF_INET6, address, &peer->sin6_addr);
	}

	status_t status = _kern_generic_syscall(NET_POLICY_SYSCALLS,
		NET_POLICY_SHUTDOWN, &request, sizeof(request));
	*_count = sLastCount = request.count;
	return status;
}


/*!	Opens a listening socket on a free loopback port of \a family and
	returns it; its port in \a _port.
*/
static int
listen_on(int family, int* _port)
{
	struct sockaddr_storage address;
	memset(&address, 0, sizeof(address));
	socklen_t length;
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_len = length = sizeof(*in);
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_len = length = sizeof(*in6);
		in6->sin6_family = AF_INET6;
		in6->sin6_addr = in6addr_loopback;
	}

	int fd = socket(family, SOCK_STREAM, 0);
	if (fd < 0 || bind(fd, (struct sockaddr*)&address, length) != 0
		|| listen(fd, 8) != 0
		|| getsockname(fd, (struct sockaddr*)&address, &length) != 0) {
		return -1;
	}
	*_port = ntohs(family == AF_INET
		? ((struct sockaddr_in*)&address)->sin_port
		: ((struct sockaddr_in6*)&address)->sin6_port);
	return fd;
}


/*!	Connects to the listener \a server at \a port; the accepted end goes to
	\a _accepted. Returns the connecting end.
*/
static int
connect_to(int server, int family, int port, int* _accepted)
{
	struct sockaddr_storage address;
	memset(&address, 0, sizeof(address));
	socklen_t length;
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_len = length = sizeof(*in);
		in->sin_family = AF_INET;
		in->sin_port = htons(port);
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_len = length = sizeof(*in6);
		in6->sin6_family = AF_INET6;
		in6->sin6_port = htons(port);
		in6->sin6_addr = in6addr_loopback;
	}

	int fd = socket(family, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr*)&address, length) != 0)
		return -1;
	*_accepted = accept(server, NULL, NULL);
	return *_accepted < 0 ? -1 : fd;
}


/*!	Whether the connection at \a fd was shut down: a shut-down socket reads
	the end of the stream at once, an open one has nothing to read. (A
	blocking read with a timeout, as a MSG_DONTWAIT one on a socket shut
	down for reading reports EWOULDBLOCK, not the end of the stream.)
*/
static bool
is_cut(int fd)
{
	struct timeval timeout = { 0, 200000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	char byte;
	return recv(fd, &byte, 1, 0) == 0;
}


int
main()
{
	if (geteuid() != 0) {
		puts("net_policy_shutdown_test: run as root");
		return 2;
	}

	int32 count;
	check(cut(-1, AF_INET, "0.0.0.0", 0, &count) == B_NOT_ALLOWED,
		"refused to a program that is not the decider");

	port_id port = create_port(16, "net_policy_shutdown_test");
	status_t status = _kern_generic_syscall(NET_POLICY_SYSCALLS,
		NET_POLICY_ATTACH, &port, sizeof(port));
	if (status != B_OK) {
		printf("net_policy_shutdown_test: cannot attach as the decider: %s "
			"(is a firewall running?)\n", strerror(status));
		return 2;
	}

	int port4, port6, server4, server6, peer4a, peer4b, peer6;
	int client4a, client4b, client6;
	server4 = listen_on(AF_INET, &port4);
	server6 = listen_on(AF_INET6, &port6);
	client4a = server4 < 0 ? -1 : connect_to(server4, AF_INET, port4, &peer4a);
	client4b = server4 < 0 ? -1 : connect_to(server4, AF_INET, port4, &peer4b);
	client6 = server6 < 0 ? -1 : connect_to(server6, AF_INET6, port6, &peer6);
	if (client4a < 0 || client4b < 0 || client6 < 0) {
		printf("net_policy_shutdown_test: loopback connections: %s\n",
			strerror(errno));
		_kern_generic_syscall(NET_POLICY_SYSCALLS, NET_POLICY_DETACH, NULL, 0);
		return 2;
	}
	team_id team = getpid();

	check(cut(-1, AF_INET, "127.0.0.1", port4 + 1, &count) == B_OK
			&& count == 0 && !is_cut(client4a) && !is_cut(client4b),
		"another port cuts nothing");
	check(cut(team + 100000, AF_INET, "0.0.0.0", 0, &count) == B_OK
			&& count == 0 && !is_cut(client4a),
		"another team cuts nothing");
	check(cut(-2, AF_INET, "0.0.0.0", 0, &count) == B_BAD_VALUE
			&& !is_cut(client4a),
		"a negative team other than -1 is refused");
	check(cut(-1, AF_INET, "10.255.255.1", port4, &count) == B_OK
			&& count == 0 && !is_cut(client4a),
		"another address cuts nothing");

	// Only the connecting ends have port4 as the peer's port; the accepted
	// ends are connected to the clients' ports (and read the end of the
	// stream once their client is cut, so they cannot tell).
	close(client4b);
	check(cut(team, AF_INET, "127.0.0.1", port4, &count) == B_OK
			&& count == 1 && is_cut(client4a),
		"the team's connection to the address and port is cut, a closed "
			"one is not counted");
	check(!is_cut(client6), "an IPv4 cut leaves IPv6 alone");
	check(cut(-1, AF_INET6, "::", port6, &count) == B_OK && count == 1
			&& is_cut(client6),
		"IPv6: any address, the port");
	// the two accepted ends, and client4a again (it is still open)
	check(cut(team, AF_INET, "0.0.0.0", 0, &count) == B_OK && count == 3,
		"any address and port: all of the team's open IPv4 connections");

	_kern_generic_syscall(NET_POLICY_SYSCALLS, NET_POLICY_DETACH, NULL, 0);
	delete_port(port);
	close(client4a);
	close(client6);
	close(peer4a);
	close(peer4b);
	close(peer6);
	close(server4);
	close(server6);

	if (sFailed > 0) {
		printf("net_policy_shutdown_test: %d check(s) failed\n", sFailed);
		return 1;
	}
	puts("net_policy_shutdown_test: all checks passed");
	return 0;
}
