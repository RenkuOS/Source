/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Once both sides have ended a connection, what has arrived can still be
	read, followed by the end of the stream, and not by an error.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>


#define ROUNDS	20

static char sData[65536];
static int sServer;
static int sPassed;
static int sFailed;


static void
check(int ok, const char* what, const char* who, size_t size)
{
	if (ok) {
		sPassed++;
		return;
	}
	sFailed++;
	printf("FAILED: %s, %s, %zu bytes (%s)\n", what, who, size,
		strerror(errno));
}


static void
connect_pair(int* client, int* peer)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);

	*client = socket(AF_INET, SOCK_STREAM, 0);
	if (getsockname(sServer, (struct sockaddr*)&address, &length) != 0
		|| connect(*client, (struct sockaddr*)&address, length) != 0
		|| (*peer = accept(sServer, NULL, NULL)) < 0) {
		perror("connecting failed");
		exit(1);
	}
}


/*!	Reads up to the end; returns -1 on an error. */
static ssize_t
read_all(int fd)
{
	static char buffer[65536];
	ssize_t total = 0;
	ssize_t bytes;
	while ((bytes = recv(fd, buffer, sizeof(buffer), 0)) > 0)
		total += bytes;
	return bytes < 0 ? -1 : total;
}


static int
is_readable(int fd)
{
	struct pollfd poller;
	poller.fd = fd;
	poller.events = POLLIN;
	poller.revents = 0;
	return poll(&poller, 1, 1000) == 1 && (poller.revents & POLLIN) != 0;
}


/*!	The writer sends and ends its side, then the reader ends its own side
	before it reads.
*/
static void
test_end(int clientReads, size_t size, int delay)
{
	const char* who = clientReads ? "client" : "server";
	int client, peer, reader, writer;
	char byte;

	connect_pair(&client, &peer);
	reader = clientReads ? client : peer;
	writer = clientReads ? peer : client;

	if (size > 0) {
		check(send(writer, sData, size, 0) == (ssize_t)size, "send()", who,
			size);
	}
	shutdown(writer, SHUT_WR);
	usleep(delay);
	shutdown(reader, SHUT_WR);
	usleep(delay);

	check(is_readable(reader), "poll() before reading", who, size);
	check(read_all(reader) == (ssize_t)size, "read everything", who, size);
	check(is_readable(reader), "poll() at the end", who, size);
	check(recv(reader, &byte, 1, 0) == 0, "read at the end", who, size);
	check(recv(reader, &byte, 1, MSG_DONTWAIT) == 0,
		"read at the end without waiting", who, size);
	check(read_all(writer) == 0, "the writer's read", who, size);

	close(reader);
	close(writer);
}


/*!	Fetching the error of a reset must not turn it into the end of the stream. */
static void
test_fetched_error(int clientReads)
{
	const char* who = clientReads ? "client" : "peer";
	struct linger linger = {1, 0};
	int client, peer, reader, writer, error = 0;
	socklen_t length = sizeof(error);
	struct pollfd pollReader;
	char byte;

	connect_pair(&client, &peer);
	reader = clientReads ? client : peer;
	writer = clientReads ? peer : client;
	setsockopt(writer, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
	close(writer);
	pollReader.fd = reader;
	pollReader.events = POLLIN;
	check(poll(&pollReader, 1, 5000) == 1, "poll() after a reset", who, 0);
	getsockopt(reader, SOL_SOCKET, SO_ERROR, &error, &length);
	check(error == ECONNRESET, "SO_ERROR after a reset", who, 0);
	check(recv(reader, &byte, 1, 0) < 0 && errno == ENOTCONN,
		"read after SO_ERROR", who, 1);
	close(reader);
}


/*!	There, reading still has to fail. */
static void
test_errors(void)
{
	struct linger linger = {1, 0};
	int client, peer;
	char byte;

	client = socket(AF_INET, SOCK_STREAM, 0);
	check(recv(client, &byte, 1, 0) < 0 && errno == ENOTCONN,
		"read without a connection", "client", 1);
	close(client);

	connect_pair(&client, &peer);
	setsockopt(peer, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
	close(peer);
	usleep(1000);
	check(recv(client, &byte, 1, 0) < 0 && errno == ECONNRESET,
		"read after a reset", "client", 1);
	close(client);

	test_fetched_error(0);
	test_fetched_error(1);
}


/*	Forged segments, for what the other side of a connection would never send.
	They need its sequence numbers, which are taken from a segment it did send.
*/

struct tcp_segment {
	uint16_t	source_port;
	uint16_t	destination_port;
	uint32_t	sequence;
	uint32_t	acknowledge;
	uint8_t		header_length;
	uint8_t		flags;
	uint16_t	window;
	uint16_t	checksum;
	uint16_t	urgent;
	uint8_t		options[40 + 4];
		// and data after them
};

#define FLAG_SYN	0x02
#define FLAG_ACK	0x10


static int
raw_socket(void)
{
	struct timeval timeout = {2, 0};
	int fd = socket(AF_INET, SOCK_RAW, IPPROTO_TCP);
	if (fd < 0) {
		perror("raw socket");
		exit(1);
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	return fd;
}


static uint16_t
port_of(int fd)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	memset(&address, 0, sizeof(address));
	getsockname(fd, (struct sockaddr*)&address, &length);
	return address.sin_port;
}


static size_t
min_size(size_t a, size_t b)
{
	return a < b ? a : b;
}


/*!	Has \a from send a byte, and finds that segment. */
static int
capture_segment(int raw, int from, int to, struct tcp_segment* segment)
{
	uint8_t packet[2048];
	ssize_t bytes;
	if (send(from, "x", 1, 0) != 1)
		return 0;
	while ((bytes = recv(raw, packet, sizeof(packet), 0)) > 0) {
		size_t header = (packet[0] & 0xf) * 4;
		if ((packet[0] >> 4) != 4 || bytes < (ssize_t)header + 20)
			continue;
		memcpy(segment, packet + header, min_size(bytes - header,
			sizeof(*segment)));
		if (segment->source_port == port_of(from)
			&& segment->destination_port == port_of(to)
			&& bytes == (ssize_t)header + (segment->header_length >> 4) * 4 + 1)
			return 1;
	}
	return 0;
}


/*!	Sends a segment that follows the captured one. It has the same options, as
	a segment without the timestamps would be dropped.
*/
static int
forge_segment(int raw, struct tcp_segment segment, uint8_t flags,
	uint32_t acknowledgeOffset, size_t size)
{
	struct sockaddr_in address;
	uint16_t words[sizeof(segment) / 2];
	size_t header = (segment.header_length >> 4) * 4;
	uint32_t sum = 2 * ((INADDR_LOOPBACK >> 16) + (INADDR_LOOPBACK & 0xffff))
		+ IPPROTO_TCP + header + size;
	size_t i;

	segment.sequence = htonl(ntohl(segment.sequence) + 1);
	segment.acknowledge = htonl(ntohl(segment.acknowledge)
		+ acknowledgeOffset);
	segment.flags = flags;
	segment.checksum = 0;
	segment.urgent = 0;
	memset((uint8_t*)&segment + header, 0, sizeof(segment) - header);

	memcpy(words, &segment, sizeof(words));
	for (i = 0; i < sizeof(words) / 2; i++)
		sum += ntohs(words[i]);
	while (sum > 0xffff)
		sum = (sum >> 16) + (sum & 0xffff);
	segment.checksum = htons(~sum);

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return sendto(raw, &segment, header + size, 0, (struct sockaddr*)&address,
		sizeof(address)) == (ssize_t)(header + size);
}


/*!	A SYN in the middle of the connection must neither end it nor look like the
	end of the stream, also if the program is already waiting for data: anyone
	could forge it (RFC 5961 section 4.2).
*/
static void
test_stray_synchronize(int waiting)
{
	const char* who = waiting ? "waiting" : "not waiting";
	struct timeval timeout = {3, 0};
	struct tcp_segment segment;
	int raw = raw_socket();
	int client, peer;
	pid_t child = -1;
	char byte;

	connect_pair(&client, &peer);
	setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	check(capture_segment(raw, client, peer, &segment), "capture a segment",
		who, 1);
	check(recv(peer, &byte, 1, 0) == 1, "read the captured byte", who, 1);

	if (waiting) {
		child = fork();
		if (child == 0) {
			usleep(100000);
			if (!forge_segment(raw, segment, FLAG_SYN | FLAG_ACK, 0, 0))
				_exit(1);
			usleep(20000);
			_exit(send(client, "x", 1, 0) == 1 ? 0 : 1);
		}
	} else {
		check(forge_segment(raw, segment, FLAG_SYN | FLAG_ACK, 0, 0),
			"forge a SYN", who, 0);
		usleep(20000);
		check(send(client, "x", 1, 0) == 1, "send after a SYN", who, 1);
	}
	check(recv(peer, &byte, 1, 0) == 1, "read after a SYN", who, 1);
	if (child > 0)
		waitpid(child, NULL, 0);

	close(client);
	close(peer);
	close(raw);
}


int
main(void)
{
	static const size_t kSizes[] = {0, 3, 30000};
	struct sockaddr_in address;
	int round;
	size_t i;

	signal(SIGPIPE, SIG_IGN);
	alarm(60);

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sServer = socket(AF_INET, SOCK_STREAM, 0);
	if (bind(sServer, (struct sockaddr*)&address, sizeof(address)) != 0
		|| listen(sServer, 5) != 0) {
		perror("listen");
		return 1;
	}

	for (round = 0; round < ROUNDS && sFailed == 0; round++) {
		for (i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
			test_end(0, kSizes[i], 0);
			test_end(1, kSizes[i], 0);
			test_end(0, kSizes[i], 2000);
			test_end(1, kSizes[i], 2000);
		}
		test_errors();
	}

	test_stray_synchronize(0);
	test_stray_synchronize(1);

	printf("%d passed, %d failed\n", sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
