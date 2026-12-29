/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Uses sockets again after a refused connect(): to connect to the same or
	another port, and to listen. The endpoint used to stay in the kernel's
	connection table with its old addresses as well, which corrupted the table:
	connections were refused, and the kernel hung or panicked sooner or later.

	Also connects again after a connection was reset with data left in both
	directions. That data used to stay in the queues for the next connection,
	which got it, or the kernel panicked.
*/


#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


#define SOCKETS			50
#define CLOSED_PORTS	40


static void
fail(const char* what, int round)
{
	printf("FAILED: %s, round %d (%s)\n", what, round, strerror(errno));
	exit(1);
}


static struct sockaddr_in
loopback(int port)
{
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(port);
	return address;
}


static int
port_of(int fd)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	if (getsockname(fd, (struct sockaddr*)&address, &length) != 0)
		return -1;
	return ntohs(address.sin_port);
}


static int
connect_to(int fd, int port)
{
	struct sockaddr_in address = loopback(port);
	return connect(fd, (struct sockaddr*)&address, sizeof(address));
}


static int
bound_socket(void)
{
	struct sockaddr_in address = loopback(0);
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0)
		fail("bind", 0);
	return fd;
}


static void
test_left_data(int server, int round)
{
	static char data[65536];
	struct pollfd client;
	int peer;
	int i;

	client.fd = socket(AF_INET, SOCK_STREAM, 0);
	client.events = POLLIN;
	if (connect_to(client.fd, port_of(server)) != 0)
		fail("connect() for the left data", round);
	peer = accept(server, NULL, NULL);

	/* leave data nobody reads, more than the other side has space for */
	if (send(peer, "old", 3, 0) != 3)
		fail("send() to the client", round);
	memset(data, 'A', sizeof(data));
	fcntl(client.fd, F_SETFL, O_NONBLOCK);
	while (send(client.fd, data, sizeof(data), 0) > 0)
		;
	if (errno != EWOULDBLOCK)
		fail("fill the send queue", round);
	fcntl(client.fd, F_SETFL, 0);

	/* this resets the connection, as there is data left */
	close(peer);
	for (i = 0; i < 500 && (poll(&client, 1, 0) < 1
			|| (client.revents & (POLLERR | POLLHUP)) == 0); i++)
		usleep(1000);

	if (connect_to(client.fd, port_of(server)) != 0)
		fail("connect() after a reset", round);
	peer = accept(server, NULL, NULL);
	if (send(client.fd, "new", 3, 0) != 3)
		fail("send() after a reset", round);
	if (recv(peer, data, sizeof(data), 0) != 3 || memcmp(data, "new", 3) != 0)
		fail("the server should only get the new data", round);
	if (send(peer, "NEW", 3, 0) != 3)
		fail("send() from the server", round);
	if (recv(client.fd, data, sizeof(data), 0) != 3
		|| memcmp(data, "NEW", 3) != 0)
		fail("the client should only get the new data", round);

	close(client.fd);
	close(peer);
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	int server = bound_socket();
	int serverPort = port_of(server);
	int closedPorts[CLOSED_PORTS];
	int clients[SOCKETS];
	int accepted[SOCKETS];
	int round, i;
	char byte;

	alarm(60);

	if (listen(server, 10) != 0)
		fail("listen", 0);

	/* nobody listens on these */
	for (i = 0; i < CLOSED_PORTS; i++)
		closedPorts[i] = port_of(bound_socket());

	for (round = 0; round < rounds; round++) {
		test_left_data(server, round);

		for (i = 0; i < SOCKETS; i++) {
			int fd = clients[i] = socket(AF_INET, SOCK_STREAM, 0);

			if (connect_to(fd, closedPorts[i % CLOSED_PORTS]) == 0
				|| errno != ECONNREFUSED)
				fail("first connect() should be refused", round);
			if (connect_to(fd, closedPorts[i % CLOSED_PORTS]) == 0
				|| errno != ECONNREFUSED)
				fail("the same connect() should be refused again", round);
			if (connect_to(fd, closedPorts[(round + i + 1) % CLOSED_PORTS]) == 0
				|| errno != ECONNREFUSED)
				fail("second connect() should be refused", round);

			if (i % 5 == 4) {
				/* listen with the same socket instead */
				int client = socket(AF_INET, SOCK_STREAM, 0);
				if (listen(fd, 1) != 0)
					fail("listen() after connect()", round);
				if (connect_to(client, port_of(fd)) != 0)
					fail("connect to the socket", round);
				accepted[i] = accept(fd, NULL, NULL);
				close(fd);
				clients[i] = client;
			} else {
				if (connect_to(fd, serverPort) != 0)
					fail("connect() after refused ones", round);
				accepted[i] = accept(server, NULL, NULL);
			}
		}

		for (i = 0; i < SOCKETS; i++) {
			byte = (char)i;
			if (send(clients[i], &byte, 1, 0) != 1
				|| recv(accepted[i], &byte, 1, 0) != 1 || byte != (char)i)
				fail("exchange data", round);
			close(clients[i]);
			close(accepted[i]);
		}
	}

	printf("passed: %d sockets\n", rounds * SOCKETS);
	return 0;
}
