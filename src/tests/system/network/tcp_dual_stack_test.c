/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Tests TCP over IPv4 on IPv6 sockets, with IPV6_V6ONLY turned off (RFC 3493,
	sections 3.7 and 5.3). Uses the loopback interface only.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailed;
static int sPassed;


static void
check(int ok, const char* what)
{
	if (ok)
		sPassed++;
	else {
		int error = errno;
		sFailed++;
		printf("FAILED: %s (%s)\n", what, strerror(error));
	}
}


static struct sockaddr_in6
ip6(const char* address, int port)
{
	struct sockaddr_in6 result;
	memset(&result, 0, sizeof(result));
	result.sin6_family = AF_INET6;
	result.sin6_port = htons(port);
	inet_pton(AF_INET6, address, &result.sin6_addr);
	return result;
}


static struct sockaddr_in
ip4(const char* address, int port)
{
	struct sockaddr_in result;
	memset(&result, 0, sizeof(result));
	result.sin_family = AF_INET;
	result.sin_port = htons(port);
	inet_pton(AF_INET, address, &result.sin_addr);
	return result;
}


static int
socket6(int v6Only)
{
	int fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6Only, sizeof(v6Only))
			!= 0) {
		printf("FAILED: setsockopt(IPV6_V6ONLY, %d) (%s)\n", v6Only,
			strerror(errno));
		exit(1);
	}
	return fd;
}


static int
bind6(int fd, const char* address, int port)
{
	struct sockaddr_in6 local = ip6(address, port);
	return bind(fd, (struct sockaddr*)&local, sizeof(local));
}


static int
bind4(int fd, const char* address, int port)
{
	struct sockaddr_in local = ip4(address, port);
	return bind(fd, (struct sockaddr*)&local, sizeof(local));
}


static int
connect6(int fd, const char* address, int port)
{
	struct sockaddr_in6 peer = ip6(address, port);
	return connect(fd, (struct sockaddr*)&peer, sizeof(peer));
}


static int
connect4(int fd, const char* address, int port)
{
	struct sockaddr_in peer = ip4(address, port);
	return connect(fd, (struct sockaddr*)&peer, sizeof(peer));
}


static int
port_of(int fd)
{
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	if (getsockname(fd, (struct sockaddr*)&address, &length) != 0)
		return -1;
	/* at the same offset for both families */
	return ntohs(((struct sockaddr_in*)&address)->sin_port);
}


static int
is_address(const struct sockaddr_storage* address, socklen_t length,
	const char* expected)
{
	char buffer[INET6_ADDRSTRLEN];
	const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)address;
	if (address->ss_family != AF_INET6 || length != sizeof(*in6)
		|| inet_ntop(AF_INET6, &in6->sin6_addr, buffer, sizeof(buffer)) == NULL)
		return 0;
	if (strcmp(buffer, expected) != 0) {
		printf("got %s instead of %s\n", buffer, expected);
		return 0;
	}
	return 1;
}


/*!	Listens on an IPv6 only socket, and binds an IPv4 one to the same port, so
	that no other program (or copy of this test) can answer there.
*/
static int
listen6_only(const char* address6, const char* address4, int* _other)
{
	int i;
	for (i = 0; i < 100; i++) {
		int fd = socket(AF_INET6, SOCK_STREAM, 0);
		*_other = socket(AF_INET, SOCK_STREAM, 0);
		if (bind6(fd, address6, 0) == 0 && listen(fd, 5) == 0
			&& bind4(*_other, address4, port_of(fd)) == 0)
			return fd;
		close(fd);
		close(*_other);
	}
	return -1;
}


static int
exchange(int a, int b)
{
	char buffer[8];
	return send(a, "ping", 4, 0) == 4
		&& recv(b, buffer, sizeof(buffer), 0) == 4
		&& memcmp(buffer, "ping", 4) == 0
		&& send(b, "pong!", 5, 0) == 5
		&& recv(a, buffer, sizeof(buffer), 0) == 5
		&& memcmp(buffer, "pong!", 5) == 0;
}


static int
accept_soon(int listener, struct sockaddr_storage* peer, socklen_t* length)
{
	struct pollfd entry;
	entry.fd = listener;
	entry.events = POLLIN;
	if (poll(&entry, 1, 2000) != 1) {
		errno = ETIMEDOUT;
		return -1;
	}
	return accept(listener, (struct sockaddr*)peer, length);
}


static void
test_accept(void)
{
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	int value = -1;
	socklen_t valueLength = sizeof(value);

	int listener = socket6(0);
	int client4 = socket(AF_INET, SOCK_STREAM, 0);
	int client6 = socket(AF_INET6, SOCK_STREAM, 0);
	int port, server;

	check(bind6(listener, "::", 0) == 0, "bind()");
	check(listen(listener, 5) == 0, "listen()");
	port = port_of(listener);

	check(connect4(client4, "127.0.0.1", port) == 0, "connect over IPv4");
	server = accept_soon(listener, &address, &length);
	check(server >= 0, "accept an IPv4 connection");
	check(is_address(&address, length, "::ffff:127.0.0.1"),
		"accept() returns a mapped address");
	check(((struct sockaddr_in6*)&address)->sin6_port
			== htons(port_of(client4)), "accept() returns the peer's port");

	length = sizeof(address);
	check(getpeername(server, (struct sockaddr*)&address, &length) == 0
			&& is_address(&address, length, "::ffff:127.0.0.1"),
		"getpeername() returns a mapped address");
	length = sizeof(address);
	check(getsockname(server, (struct sockaddr*)&address, &length) == 0
			&& is_address(&address, length, "::ffff:127.0.0.1")
			&& port_of(server) == port,
		"getsockname() returns a mapped address");
	check(getsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY, &value, &valueLength)
			== 0 && value == 0, "the accepted socket isn't IPv6 only");
	check(exchange(client4, server), "exchange data over IPv4");

	/* the listener still gets IPv6, too */
	check(connect6(client6, "::1", port) == 0, "connect over IPv6");
	length = sizeof(address);
	value = accept_soon(listener, &address, &length);
	check(value >= 0, "accept an IPv6 connection");
	check(is_address(&address, length, "::1"),
		"accept() returns the IPv6 address");
	check(exchange(client6, value), "exchange data over IPv6");
	close(value);

	/* established connections survive the listener */
	close(listener);
	check(exchange(client4, server), "exchange data without the listener");

	close(client4);
	check(recv(server, &value, 1, 0) == 0, "the end of the connection");
	close(server);
	close(client6);
}


static void
test_connect(void)
{
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	int one = 1;
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	int client = socket6(0);
	int other;
	int server, port, fd;

	check(bind4(listener, "127.0.0.1", 0) == 0 && listen(listener, 5) == 0,
		"listen over IPv4");
	port = port_of(listener);

	/* options set before connect() have to stay */
	check(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0,
		"TCP_NODELAY");
	check(connect6(client, "::ffff:127.0.0.1", port) == 0,
		"connect to a mapped address");
	server = accept_soon(listener, &address, &length);
	check(server >= 0 && address.ss_family == AF_INET,
		"the IPv4 server sees an IPv4 connection");
	check(exchange(client, server), "exchange data");
	length = sizeof(address);
	check(getpeername(client, (struct sockaddr*)&address, &length) == 0
			&& is_address(&address, length, "::ffff:127.0.0.1"),
		"getpeername() of the client");
	length = sizeof(address);
	check(getsockname(client, (struct sockaddr*)&address, &length) == 0
			&& is_address(&address, length, "::ffff:127.0.0.1"),
		"getsockname() of the client");
	one = 0;
	length = sizeof(one);
	check(getsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, &length) == 0
			&& one != 0, "TCP_NODELAY is still set");
	close(client);
	close(server);

	/* bound to any address first: keeps the port */
	client = socket6(0);
	check(bind6(client, "::", 0) == 0, "bind the client");
	one = port_of(client);
	check(connect6(client, "::ffff:127.0.0.1", port) == 0,
		"connect the bound client");
	check(port_of(client) == one, "the client keeps its port");
	server = accept_soon(listener, &address, &length);
	check(exchange(client, server), "exchange data with the bound client");
	close(client);
	close(server);

	/* bound to an IPv6 address: cannot use IPv4 */
	client = socket6(0);
	check(bind6(client, "::1", 0) == 0, "bind to ::1");
	check(connect6(client, "::ffff:127.0.0.1", port) != 0,
		"no IPv4 from an IPv6 address");
	close(client);

	/* bound to a mapped address */
	client = socket6(0);
	check(bind6(client, "::ffff:127.0.0.1", 0) == 0,
		"bind to a mapped address");
	check(connect6(client, "::ffff:127.0.0.1", port) == 0,
		"connect from a mapped address");
	server = accept_soon(listener, &address, &length);
	check(exchange(client, server), "exchange data from a mapped address");
	close(client);
	close(server);

	/* refused over IPv4, then the same socket over IPv6 */
	fd = listen6_only("::1", "127.0.0.1", &other);
	check(fd >= 0, "listen over IPv6");
	one = port_of(fd);
	client = socket6(0);
	check(connect6(client, "::ffff:127.0.0.1", one) != 0
		&& errno == ECONNREFUSED, "nobody listens over IPv4");
	check(connect6(client, "::1", one) == 0, "connect over IPv6 instead");
	server = accept_soon(fd, &address, &length);
	check(exchange(client, server), "exchange data over IPv6 instead");
	close(client);
	close(server);
	close(fd);
	close(other);
	close(listener);
}


static void
test_v6_only(void)
{
	int value = -1;
	socklen_t length = sizeof(value);
	int fd, port, other, client;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	check(getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &value, &length) == 0
		&& value == 1, "sockets are IPv6 only by default");
	close(fd);
	fd = listen6_only("::", "0.0.0.0", &other);
	check(fd >= 0, "IPv4 can use the port of an IPv6 only listener");
	port = port_of(fd);
	client = socket(AF_INET, SOCK_STREAM, 0);
	check(connect4(client, "127.0.0.1", port) != 0 && errno == ECONNREFUSED,
		"an IPv6 only listener refuses IPv4");
	close(client);
	check(listen(other, 5) == 0, "listen over IPv4 on the same port");
	close(other);

	value = 0;
	check(setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &value, sizeof(value)) != 0,
		"IPV6_V6ONLY cannot be changed anymore");
	close(fd);

	fd = socket6(1);
	check(connect6(fd, "::ffff:127.0.0.1", port) != 0,
		"no mapped addresses on an IPv6 only socket");
	close(fd);

	fd = socket6(0);
	check(connect4(fd, "127.0.0.1", port) != 0 && errno == EAFNOSUPPORT,
		"no AF_INET addresses on an IPv6 socket");
	check(bind4(fd, "127.0.0.1", 0) != 0 && errno == EAFNOSUPPORT,
		"cannot bind to AF_INET addresses, either");
	close(fd);
}


static void
test_conflicts(void)
{
	int one = 1;
	int dual = socket6(0);
	int other = socket(AF_INET, SOCK_STREAM, 0);
	int port;

	check(bind6(dual, "::", 0) == 0, "bind both");
	port = port_of(dual);
	check(bind4(other, "0.0.0.0", port) != 0 && errno == EADDRINUSE,
		"the IPv4 port is taken by the IPv6 socket");
	check(listen(dual, 5) == 0, "listen on both");
	setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	check(bind4(other, "0.0.0.0", port) != 0 && errno == EADDRINUSE,
		"the IPv4 port is taken by the IPv6 listener");
	close(dual);
	check(bind4(other, "0.0.0.0", port) == 0, "the IPv4 port is free again");

	dual = socket6(0);
	check(bind6(dual, "::", port) != 0 && errno == EADDRINUSE,
		"the port is taken by the IPv4 socket");
	check(bind6(dual, "::1", port) == 0, "but not for an IPv6 address");
	close(dual);

	/* two bound sockets that agree to share, only one can listen */
	dual = socket6(0);
	setsockopt(dual, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	check(bind6(dual, "::", port) == 0, "share the port with SO_REUSEADDR");
	check(listen(other, 5) == 0, "one listens");
	check(listen(dual, 5) != 0 && errno == EADDRINUSE, "the other cannot");
	close(dual);
	close(other);
}


/*!	Many connections of both kinds, so that ports, endpoints, and references
	of either family would run out if any were lost.
*/
static void
test_many(int count)
{
	int listener = socket6(0);
	int port, i;

	check(bind6(listener, "::", 0) == 0 && listen(listener, 10) == 0,
		"listen for many");
	port = port_of(listener);

	for (i = 0; i < count; i++) {
		int client = i % 3 == 0 ? socket(AF_INET, SOCK_STREAM, 0) : socket6(0);
		int result, server;
		if (i % 3 == 0)
			result = connect4(client, "127.0.0.1", port);
		else if (i % 3 == 1)
			result = connect6(client, "::ffff:127.0.0.1", port);
		else
			result = connect6(client, "::1", port);
		if (result != 0)
			break;
		server = accept(listener, NULL, NULL);
		if (server < 0 || !exchange(client, server))
			break;
		if (i % 2 == 0) {
			close(client);
			close(server);
		} else {
			close(server);
			close(client);
		}
	}

	check(i == count, "many connections");
	close(listener);
}


/*!	A listener bound to a mapped address only gets IPv4 connections, but accept()
	returns IPv6 sockets, as always.
*/
static void
test_mapped_listener(const char* listenAddress)
{
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	int listener = socket6(0);
	int client4 = socket(AF_INET, SOCK_STREAM, 0);
	int client6 = socket6(0);
	int port, server;
	char byte;

	/* on failure, the client would wait for a long time */
	struct timeval timeout = {5, 0};
	setsockopt(client4, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	setsockopt(client6, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

	check(bind6(listener, listenAddress, 0) == 0 && listen(listener, 5) == 0,
		"listen on a mapped address");
	port = port_of(listener);

	if (connect4(client4, "127.0.0.1", port) != 0) {
		check(0, "connect to a listener on a mapped address");
		close(listener);
		close(client4);
		close(client6);
		return;
	}
	server = accept_soon(listener, &address, &length);
	check(server >= 0 && is_address(&address, length, "::ffff:127.0.0.1"),
		"accept on a mapped address");
	check(exchange(client4, server), "exchange data on a mapped address");

	/* the address recvfrom() returns, if any, is an IPv6 one, too */
	check(send(client4, "x", 1, 0) == 1, "send for recvfrom()");
	memset(&address, 0, sizeof(address));
	length = sizeof(address);
	check(recvfrom(server, &byte, 1, 0, (struct sockaddr*)&address, &length)
			== 1 && (length == 0
				|| is_address(&address, length, "::ffff:127.0.0.1")),
		"recvfrom() returns a mapped address");
	close(server);

	check(connect6(client6, "::ffff:127.0.0.1", port) == 0,
		"connect to a mapped address as well");
	length = sizeof(address);
	server = accept_soon(listener, &address, &length);
	check(exchange(client6, server), "exchange data between mapped addresses");
	close(server);

	close(client4);
	close(client6);
	close(listener);
}


/*!	A connect() with a family that can't be used must not unbind the socket. */
static void
test_wrong_family(void)
{
	struct sockaddr_in6 address = ip6("::1", 1);
	int fd = socket6(0);
	int port;

	check(bind6(fd, "::", 0) == 0, "bind before the wrong family");
	port = port_of(fd);
	address.sin6_family = AF_UNSPEC;
	check(connect(fd, (struct sockaddr*)&address, sizeof(address)) != 0,
		"connect with AF_UNSPEC");
	check(port > 0 && port_of(fd) == port, "the socket keeps its port");
	check(listen(fd, 5) == 0, "the socket can still listen");
	close(fd);
}


int
main(int argc, char** argv)
{
	alarm(60);
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_accept();
	test_connect();
	test_mapped_listener("::ffff:127.0.0.1");
	test_mapped_listener("::ffff:0.0.0.0");
	test_wrong_family();
	test_v6_only();
	test_conflicts();
	test_many(argc > 1 ? atoi(argv[1]) : 3000);

	printf("%d passed, %d failed\n", sPassed, sFailed);
	return sFailed != 0;
}
