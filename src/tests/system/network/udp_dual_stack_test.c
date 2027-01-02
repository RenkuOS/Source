/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Tests UDP over IPv4 on IPv6 sockets, with IPV6_V6ONLY turned off (RFC 3493,
	sections 3.7 and 5.3). Uses the loopback interface only.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet6/in6.h>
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


/*!	Fills in an IPv6 address if it contains a colon, else an IPv4 one. */
static socklen_t
fill_address(struct sockaddr_storage* storage, const char* address, int port)
{
	memset(storage, 0, sizeof(*storage));
	if (strchr(address, ':') != NULL) {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)storage;
		in6->sin6_family = AF_INET6;
		in6->sin6_port = htons(port);
		inet_pton(AF_INET6, address, &in6->sin6_addr);
		return sizeof(*in6);
	} else {
		struct sockaddr_in* in = (struct sockaddr_in*)storage;
		in->sin_family = AF_INET;
		in->sin_port = htons(port);
		inet_pton(AF_INET, address, &in->sin_addr);
		return sizeof(*in);
	}
}


static int
bind_to(int fd, const char* address, int port)
{
	struct sockaddr_storage local;
	socklen_t length = fill_address(&local, address, port);
	return bind(fd, (struct sockaddr*)&local, length);
}


static int
connect_to(int fd, const char* address, int port)
{
	struct sockaddr_storage peer;
	socklen_t length = fill_address(&peer, address, port);
	return connect(fd, (struct sockaddr*)&peer, length);
}


static int
disconnect(int fd)
{
	struct sockaddr_storage none;
	memset(&none, 0, sizeof(none));
	none.ss_family = AF_UNSPEC;
	return connect(fd, (struct sockaddr*)&none, sizeof(struct sockaddr_in6));
}


static int
send_to(int fd, const char* text, const char* address, int port)
{
	struct sockaddr_storage peer;
	socklen_t length = fill_address(&peer, address, port);
	return sendto(fd, text, strlen(text), 0, (struct sockaddr*)&peer, length)
		== (ssize_t)strlen(text);
}


/*!	Receives a datagram, and compares it and the address it comes from. */
static int
receive(int fd, const char* text, const char* address, int port)
{
	char buffer[64];
	char from[INET6_ADDRSTRLEN];
	struct sockaddr_storage peer;
	socklen_t length = sizeof(peer);
	struct pollfd entry;
	ssize_t bytes;
	const void* data;

	entry.fd = fd;
	entry.events = POLLIN;
	if (poll(&entry, 1, 1000) != 1) {
		errno = ETIMEDOUT;
		return 0;
	}

	bytes = recvfrom(fd, buffer, sizeof(buffer), 0, (struct sockaddr*)&peer,
		&length);
	if (bytes != (ssize_t)strlen(text) || memcmp(buffer, text, bytes) != 0)
		return 0;

	data = peer.ss_family == AF_INET6
		? (void*)&((struct sockaddr_in6*)&peer)->sin6_addr
		: (void*)&((struct sockaddr_in*)&peer)->sin_addr;
	if (inet_ntop(peer.ss_family, data, from, sizeof(from)) == NULL)
		return 0;
	if (strcmp(from, address) != 0
		|| ntohs(((struct sockaddr_in*)&peer)->sin_port) != port) {
		printf("got %s port %d\n", from,
			ntohs(((struct sockaddr_in*)&peer)->sin_port));
		return 0;
	}
	return 1;
}


static int
nothing_to_receive(int fd)
{
	struct pollfd entry;
	entry.fd = fd;
	entry.events = POLLIN;
	return poll(&entry, 1, 50) == 0;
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
dual_socket(void)
{
	int off = 0;
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)) != 0) {
		printf("FAILED: setsockopt(IPV6_V6ONLY, 0) (%s)\n", strerror(errno));
		exit(1);
	}
	return fd;
}


static void
test_server(void)
{
	int server = dual_socket();
	int client4 = socket(AF_INET, SOCK_DGRAM, 0);
	int client6 = socket(AF_INET6, SOCK_DGRAM, 0);
	int port, port4, port6;

	check(bind_to(server, "::", 0) == 0, "bind the server");
	check(bind_to(client4, "127.0.0.1", 0) == 0, "bind the IPv4 client");
	check(bind_to(client6, "::1", 0) == 0, "bind the IPv6 client");
	port = port_of(server);
	port4 = port_of(client4);
	port6 = port_of(client6);

	check(send_to(client4, "four", "127.0.0.1", port), "send over IPv4");
	check(receive(server, "four", "::ffff:127.0.0.1", port4),
		"receive over IPv4 from a mapped address");
	check(send_to(server, "reply four", "::ffff:127.0.0.1", port4),
		"reply to a mapped address");
	check(receive(client4, "reply four", "127.0.0.1", port),
		"the IPv4 client gets the reply");

	check(send_to(client6, "six", "::1", port), "send over IPv6");
	check(receive(server, "six", "::1", port6), "receive over IPv6");
	check(send_to(server, "reply six", "::1", port6), "reply over IPv6");
	check(receive(client6, "reply six", "::1", port),
		"the IPv6 client gets the reply");

	close(server);
	close(client4);
	close(client6);
}


static void
test_connect(void)
{
	int server4 = socket(AF_INET, SOCK_DGRAM, 0);
	int server6 = socket(AF_INET6, SOCK_DGRAM, 0);
	int client = dual_socket();
	int port4, port6, port;

	bind_to(server4, "127.0.0.1", 0);
	bind_to(server6, "::1", 0);
	port4 = port_of(server4);
	port6 = port_of(server6);

	check(connect_to(client, "::ffff:127.0.0.1", port4) == 0,
		"connect to a mapped address");
	port = port_of(client);
	check(send(client, "hello", 5, 0) == 5, "send to the connected address");
	check(receive(server4, "hello", "127.0.0.1", port), "it arrives");
	check(send_to(server4, "answer", "127.0.0.1", port), "answer");
	check(receive(client, "answer", "::ffff:127.0.0.1", port4),
		"the answer arrives");

	check(connect_to(client, "::1", port6) == 0, "connect to IPv6 instead");
	check(port_of(client) == port, "the port stays the same");
	check(send(client, "hello", 5, 0) == 5, "send to IPv6");
	check(receive(server6, "hello", "::1", port), "it arrives over IPv6");

	check(connect_to(client, "::ffff:127.0.0.1", port4) == 0,
		"connect to the mapped address again");
	check(disconnect(client) == 0, "disconnect");
	check(send_to(client, "both", "::1", port6),
		"send over IPv6 after disconnecting");
	check(receive(server6, "both", "::1", port), "it arrives over IPv6");
	check(send_to(client, "both", "::ffff:127.0.0.1", port4),
		"send over IPv4 after disconnecting");
	check(receive(server4, "both", "127.0.0.1", port), "it arrives over IPv4");
	close(client);

	/* without binding or connecting first */
	client = dual_socket();
	check(send_to(client, "direct", "::ffff:127.0.0.1", port4),
		"send without binding");
	check(receive(server4, "direct", "127.0.0.1", port_of(client)),
		"it arrives");
	close(client);

	/* bound to one family */
	client = dual_socket();
	check(bind_to(client, "::ffff:127.0.0.1", 0) == 0,
		"bind to a mapped address");
	check(send_to(client, "mapped", "::ffff:127.0.0.1", port4),
		"send from a mapped address");
	check(receive(server4, "mapped", "127.0.0.1", port_of(client)),
		"it arrives");
	check(!send_to(client, "mapped", "::1", port6),
		"no IPv6 from an IPv4 address");
	close(client);
	client = dual_socket();
	check(bind_to(client, "::1", 0) == 0, "bind to an IPv6 address");
	check(!send_to(client, "no", "::ffff:127.0.0.1", port4),
		"no IPv4 from an IPv6 address");
	check(connect_to(client, "::ffff:127.0.0.1", port4) != 0,
		"cannot connect to IPv4 from an IPv6 address");
	close(client);

	close(server4);
	close(server6);
}


static void
test_v6_only(void)
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	int other = socket(AF_INET, SOCK_DGRAM, 0);
	int client = socket(AF_INET, SOCK_DGRAM, 0);
	int off = 0;
	int port;

	check(bind_to(fd, "::", 0) == 0, "bind an IPv6 only socket");
	port = port_of(fd);
	check(setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)) != 0,
		"IPV6_V6ONLY cannot be changed anymore");
	check(bind_to(other, "0.0.0.0", port) == 0, "IPv4 can use its port");
	check(send_to(client, "four", "127.0.0.1", port), "send over IPv4");
	check(receive(other, "four", "127.0.0.1", port_of(client)),
		"the IPv4 socket gets it");
	check(nothing_to_receive(fd), "the IPv6 only socket doesn't");
	close(other);
	close(fd);
	close(client);
}


static void
test_conflicts(void)
{
	int one = 1;
	int dual = dual_socket();
	int other = socket(AF_INET, SOCK_DGRAM, 0);
	int client = socket(AF_INET, SOCK_DGRAM, 0);
	int port;

	check(bind_to(dual, "::", 0) == 0, "bind both");
	port = port_of(dual);
	check(bind_to(other, "0.0.0.0", port) != 0 && errno == EADDRINUSE,
		"the IPv4 port is taken by the IPv6 socket");
	close(dual);
	check(bind_to(other, "0.0.0.0", port) == 0, "the port is free again");
	dual = dual_socket();
	check(bind_to(dual, "::", port) != 0 && errno == EADDRINUSE,
		"the port is taken by the IPv4 socket");
	check(bind_to(dual, "::1", port) == 0, "but not for an IPv6 address");
	close(dual);
	close(other);

	/* the more specific socket gets the datagram */
	dual = dual_socket();
	other = socket(AF_INET, SOCK_DGRAM, 0);
	setsockopt(dual, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	check(bind_to(dual, "::", port) == 0
		&& bind_to(other, "127.0.0.1", port) == 0, "share with SO_REUSEADDR");
	check(send_to(client, "whose", "127.0.0.1", port), "send to the port");
	check(receive(other, "whose", "127.0.0.1", port_of(client)),
		"the socket bound to the address gets it");
	check(nothing_to_receive(dual), "the other doesn't");
	close(dual);
	close(other);
	close(client);
}


static int
reuse_socket(int family, int option)
{
	int one = 1;
	int fd = family == AF_INET6 ? dual_socket() : socket(family, SOCK_DGRAM, 0);
	if (option != 0)
		setsockopt(fd, SOL_SOCKET, option, &one, sizeof(one));
	return fd;
}


/*!	Binds the first socket to \a firstAddress and a free port, and returns
	whether the second can be bound to \a secondAddress and the same port.
	The families must not make a difference for the result.
*/
static int
can_share(const char* firstAddress, int firstOption, const char* secondAddress,
	int secondOption)
{
	int first = reuse_socket(strchr(firstAddress, ':') != NULL
		? AF_INET6 : AF_INET, firstOption);
	int second = reuse_socket(strchr(secondAddress, ':') != NULL
		? AF_INET6 : AF_INET, secondOption);
	int result = bind_to(first, firstAddress, 0) == 0
		&& bind_to(second, secondAddress, port_of(first)) == 0;
	close(first);
	close(second);
	return result;
}


static void
test_reuse_options(void)
{
	static const struct {
		const char* what;
		int first;
		int second;
		int specific;
			/* whether an address and any address can share the port */
		int any;
			/* whether two sockets for any address can */
	} kTests[] = {
		{"no option", 0, 0, 0, 0},
		{"SO_REUSEADDR and nothing", SO_REUSEADDR, 0, 0, 0},
		{"nothing and SO_REUSEPORT", 0, SO_REUSEPORT, 0, 0},
		{"SO_REUSEADDR", SO_REUSEADDR, SO_REUSEADDR, 1, 0},
		{"SO_REUSEADDR and SO_REUSEPORT", SO_REUSEADDR, SO_REUSEPORT, 1, 0},
		{"SO_REUSEPORT and SO_REUSEADDR", SO_REUSEPORT, SO_REUSEADDR, 1, 0},
		{"SO_REUSEPORT", SO_REUSEPORT, SO_REUSEPORT, 1, 1}
	};
	size_t i;

	for (i = 0; i < sizeof(kTests) / sizeof(kTests[0]); i++) {
		const int first = kTests[i].first;
		const int second = kTests[i].second;
		char what[128];

		snprintf(what, sizeof(what), "an address and any address: %s",
			kTests[i].what);
		check(can_share("127.0.0.1", first, "0.0.0.0", second)
			== kTests[i].specific, what);
		check(can_share("127.0.0.1", first, "::", second)
			== kTests[i].specific, what);
		check(can_share("::", first, "127.0.0.1", second)
			== kTests[i].specific, what);

		snprintf(what, sizeof(what), "any address twice: %s", kTests[i].what);
		check(can_share("0.0.0.0", first, "0.0.0.0", second)
			== kTests[i].any, what);
		check(can_share("0.0.0.0", first, "::", second) == kTests[i].any,
			what);
		check(can_share("::", first, "0.0.0.0", second) == kTests[i].any,
			what);
	}
}


/*!	A socket that is connected, but still bound to any address, as there is no
	route to its peer: others can use its port with SO_REUSEADDR only, as they
	have another peer, or none.
*/
static void
test_connected_conflicts(void)
{
	static const char* const kAny[] = {"::", "0.0.0.0"};
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	int connected = reuse_socket(AF_INET6, SO_REUSEADDR);
	int port, i;

	if (bind_to(connected, "::", 0) != 0
		|| connect_to(connected, "2001:db8::1", 9) != 0
		|| getsockname(connected, (struct sockaddr*)&address, &length) != 0
		|| !IN6_IS_ADDR_UNSPECIFIED(
			&((struct sockaddr_in6*)&address)->sin6_addr)) {
		printf("skipped: a connected socket without a route\n");
		close(connected);
		return;
	}
	port = port_of(connected);

	for (i = 0; i < 2; i++) {
		int family = i == 0 ? AF_INET6 : AF_INET;
		int other = reuse_socket(family, SO_REUSEADDR);
		check(bind_to(other, kAny[i], port) == 0,
			"share the port of a connected socket");
		close(other);

		other = reuse_socket(family, 0);
		check(bind_to(other, kAny[i], port) != 0 && errno == EADDRINUSE,
			"but not without SO_REUSEADDR");
		close(other);
	}
	close(connected);
}


/*!	A server that hands a connected socket to a client, and binds a new one to
	the port for the others. The new one cannot be connected to the same client
	with SO_REUSEADDR only, as the two would take each other's datagrams.
*/
static void
test_rebind(int family, int option)
{
	const char* address = family == AF_INET6
		? "::ffff:127.0.0.1" : "127.0.0.1";
	const char* any = family == AF_INET6 ? "::" : "0.0.0.0";
	int client = socket(AF_INET, SOCK_DGRAM, 0);
	int otherClient = socket(AF_INET, SOCK_DGRAM, 0);
	int connected = reuse_socket(AF_INET, option);
	int server = reuse_socket(family, option);
	int port;

	bind_to(client, "127.0.0.1", 0);
	bind_to(otherClient, "127.0.0.1", 0);
	check(bind_to(connected, "0.0.0.0", 0) == 0
		&& connect_to(connected, "127.0.0.1", port_of(client)) == 0,
		"connect to the first client");
	port = port_of(connected);

	check(bind_to(server, any, port) == 0, "bind a new socket to the port");
	check(send_to(client, "first", "127.0.0.1", port), "send as first client");
	check(receive(connected, "first", "127.0.0.1", port_of(client)),
		"the connected socket gets it");
	check(send_to(otherClient, "second", "127.0.0.1", port),
		"send as second client");
	check(receive(server, "second", address, port_of(otherClient)),
		"the new socket gets it");

	check(connect_to(server, address, port_of(otherClient)) == 0,
		"connect the new socket to the second client");
	close(server);

	server = reuse_socket(family, option);
	check(bind_to(server, any, port) == 0, "bind another one");
	check((connect_to(server, address, port_of(client)) == 0)
		== (option == SO_REUSEPORT), "connect it to the first client, too");

	close(server);
	close(connected);
	close(client);
	close(otherClient);
}


/*!	IPV6_PKTINFO tells the address a datagram was sent to. */
static void
test_packet_info(void)
{
	int one = 1;
	int server = dual_socket();
	int client = socket(AF_INET, SOCK_DGRAM, 0);
	char data[16];
	char control[256];
	char address[INET6_ADDRSTRLEN] = "";
	struct iovec vec;
	struct msghdr message;
	struct cmsghdr* header;

	check(setsockopt(server, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one))
		== 0, "IPV6_RECVPKTINFO");
	setsockopt(server, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &one, sizeof(one));
	bind_to(server, "::", 0);
	check(send_to(client, "info", "127.0.0.1", port_of(server)),
		"send for the packet info");

	vec.iov_base = data;
	vec.iov_len = sizeof(data);
	memset(&message, 0, sizeof(message));
	message.msg_iov = &vec;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	check(recvmsg(server, &message, 0) == 4, "recvmsg()");
	for (header = CMSG_FIRSTHDR(&message); header != NULL;
			header = CMSG_NXTHDR(&message, header)) {
		if (header->cmsg_level == IPPROTO_IPV6
			&& header->cmsg_type == IPV6_PKTINFO) {
			struct in6_pktinfo info;
			memcpy(&info, CMSG_DATA(header), sizeof(info));
			inet_ntop(AF_INET6, &info.ipi6_addr, address, sizeof(address));
		}
	}
	check(strcmp(address, "::ffff:127.0.0.1") == 0,
		"the packet info has the mapped address");
	close(server);
	close(client);
}


int
main(int argc, char** argv)
{
	alarm(60);
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_server();
	test_connect();
	test_v6_only();
	test_conflicts();
	test_reuse_options();
	test_connected_conflicts();
	test_rebind(AF_INET, SO_REUSEADDR);
	test_rebind(AF_INET6, SO_REUSEADDR);
	test_rebind(AF_INET, SO_REUSEPORT);
	test_rebind(AF_INET6, SO_REUSEPORT);
	test_packet_info();

	printf("%d passed, %d failed\n", sPassed, sFailed);
	return sFailed != 0;
}
