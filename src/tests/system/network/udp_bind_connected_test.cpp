/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A UDP server that serves several clients from one port connects the
	socket that got a client's first datagram, then binds a fresh socket to
	the port with SO_REUSEADDR and connects that one to the next client
	(iperf3 -u -P 2 does this). Connecting the fresh socket must work, and
	each connected socket must get exactly its own peer's datagrams.
	Unconnected duplicates still need SO_REUSEPORT, and so does a second
	socket connected to the same peer from the same address: it would take
	the first one's datagrams.
*/


#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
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


static sockaddr_in
make_address(in_addr_t address, uint16_t port)
{
	sockaddr_in result;
	memset(&result, 0, sizeof(result));
	result.sin_len = sizeof(result);
	result.sin_family = AF_INET;
	result.sin_port = port;
	result.sin_addr.s_addr = address;
	return result;
}


static int
make_socket(int options)
{
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	int one = 1;
	if ((options & SO_REUSEADDR) != 0)
		setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if ((options & SO_REUSEPORT) != 0)
		setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
	struct timeval timeout = { 1, 0 };
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	return sock;
}


//! Returns 0 or the errno of the failed bind().
static int
bind_to(int sock, in_addr_t address, uint16_t port)
{
	sockaddr_in local = make_address(address, port);
	return bind(sock, (sockaddr*)&local, sizeof(local)) == 0 ? 0 : errno;
}


//! Returns 0 or the errno of the failed connect().
static int
connect_to(int sock, const sockaddr_in& peer)
{
	return connect(sock, (const sockaddr*)&peer, sizeof(peer)) == 0
		? 0 : errno;
}


static uint16_t
local_port(int sock)
{
	sockaddr_in local;
	socklen_t length = sizeof(local);
	if (getsockname(sock, (sockaddr*)&local, &length) != 0)
		return 0;
	return local.sin_port;
}


static bool
receives(int sock, const char* message)
{
	char buffer[16];
	memset(buffer, 0, sizeof(buffer));
	ssize_t bytes = recv(sock, buffer, sizeof(buffer), 0);
	return bytes == (ssize_t)strlen(message) + 1
		&& strcmp(buffer, message) == 0;
}


static bool
receives_nothing(int sock)
{
	char buffer[16];
	return recv(sock, buffer, sizeof(buffer), MSG_DONTWAIT) < 0;
}


static void
send_from(int sock, const sockaddr_in& to, const char* message)
{
	sendto(sock, message, strlen(message) + 1, 0, (const sockaddr*)&to,
		sizeof(to));
}


int
main()
{
	const in_addr_t any = htonl(INADDR_ANY);
	const in_addr_t loopback = htonl(INADDR_LOOPBACK);

	// Two clients, each on its own port.
	int client1 = make_socket(0);
	int client2 = make_socket(0);
	bind_to(client1, loopback, 0);
	bind_to(client2, loopback, 0);
	const sockaddr_in peer1 = make_address(loopback, local_port(client1));
	const sockaddr_in peer2 = make_address(loopback, local_port(client2));

	// The server's first socket, on a port of its own.
	int server1 = make_socket(SO_REUSEADDR);
	check(bind_to(server1, any, 0) == 0, "bind the first server socket");
	const uint16_t port = local_port(server1);
	const sockaddr_in server = make_address(loopback, port);

	check(bind_to(make_socket(SO_REUSEADDR), any, port) == EADDRINUSE,
		"an unconnected duplicate with SO_REUSEADDR only is refused");
	check(bind_to(make_socket(0), any, port) == EADDRINUSE,
		"a duplicate without options is refused");

	check(connect_to(server1, peer1) == 0,
		"connect the first server socket to client 1");

	int server2 = make_socket(SO_REUSEADDR);
	check(bind_to(server2, any, port) == 0,
		"bind a second socket beside the connected one");
	check(bind_to(make_socket(0), any, port) == EADDRINUSE,
		"without SO_REUSEADDR it is still refused");
	check(bind_to(make_socket(SO_REUSEADDR), any, port) == EADDRINUSE,
		"an unconnected duplicate of the second socket is refused");

	send_from(client1, server, "one");
	send_from(client2, server, "two");
	check(receives(server1, "one"),
		"client 1's datagram reaches the connected socket");
	check(receives(server2, "two"),
		"client 2's datagram reaches the second socket");
	check(receives_nothing(server1) && receives_nothing(server2),
		"neither got anything else");

	// What iperf3 -u -P 2 does next.
	check(connect_to(server2, peer2) == 0,
		"connect the second socket to client 2 beside the first");
	send_from(client1, server, "1b");
	send_from(client2, server, "2b");
	check(receives(server1, "1b"), "client 1's next datagram reaches socket 1");
	check(receives(server2, "2b"), "client 2's next datagram reaches socket 2");
	check(receives_nothing(server1) && receives_nothing(server2),
		"neither got anything else");

	// A second socket connected to client 1 from the same address would take
	// over socket 1's datagrams: refused without SO_REUSEPORT.
	int thief = make_socket(SO_REUSEADDR);
	check(bind_to(thief, any, port) == 0,
		"bind another socket beside the connected ones");
	int result = connect_to(thief, peer1);
	char what[128];
	snprintf(what, sizeof(what), "connecting another socket to client 1 from "
		"the same address is refused (%s)", strerror(result));
	check(result == EADDRINUSE, what);
	send_from(client1, server, "1c");
	check(receives(server1, "1c") && receives_nothing(thief),
		"client 1's datagram still reaches socket 1 only");
	close(thief);

	int server3 = make_socket(SO_REUSEADDR);
	check(bind_to(server3, any, port) == 0,
		"an unconnected socket binds beside the two connected ones");
	check(bind_to(make_socket(SO_REUSEADDR), any, port) == EADDRINUSE,
		"an unconnected duplicate of it is refused");

	close(server1);
	check(bind_to(make_socket(SO_REUSEADDR), any, port) == EADDRINUSE,
		"after socket 1 closes, a duplicate of the unconnected one is still "
		"refused");

	// With SO_REUSEPORT on both, two sockets connected to the same peer are
	// allowed, as before.
	int shared1 = make_socket(SO_REUSEADDR | SO_REUSEPORT);
	int shared2 = make_socket(SO_REUSEADDR | SO_REUSEPORT);
	check(bind_to(shared1, any, 0) == 0, "bind a SO_REUSEPORT socket");
	const uint16_t sharedPort = local_port(shared1);
	check(bind_to(shared2, any, sharedPort) == 0
			&& connect_to(shared1, peer2) == 0
			&& connect_to(shared2, peer2) == 0,
		"with SO_REUSEPORT on both, two sockets connect to the same peer");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
