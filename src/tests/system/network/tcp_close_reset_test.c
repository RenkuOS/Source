/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Data that arrives after close() has to be answered with a reset, or the
	sender never learns that nobody reads it (RFC 2525, section 2.17). It must
	not be after shutdown(SHUT_WR), as the data can still be read then.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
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
check(int ok, const char* what, size_t size)
{
	if (ok) {
		sPassed++;
		return;
	}
	sFailed++;
	printf("FAILED: %s, %zu bytes (%s)\n", what, size, strerror(errno));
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


/*!	Waits up to two seconds for an error, and leaves it in errno. */
static int
wait_for_error(int fd)
{
	int i;
	for (i = 0; i < 2000; i++) {
		int error = 0;
		socklen_t length = sizeof(error);
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
		if (error != 0) {
			errno = error;
			return error;
		}
		usleep(1000);
	}
	errno = 0;
	return 0;
}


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


/*!	The client sends after the server has closed. */
static void
test_send_after_close(size_t size, int answerFirst, int delay)
{
	int client, peer;
	connect_pair(&client, &peer);

	if (answerFirst)
		send(peer, "old", 3, 0);
	close(peer);
	usleep(delay);

	check(send(client, sData, size, 0) > 0, "the first send()", size);
	check(wait_for_error(client) == ECONNRESET, "reset after close()", size);
	check(send(client, "x", 1, 0) < 0, "sending on should fail", size);
	close(client);
}


/*!	The server only ends its own direction, and reads on. */
static void
test_send_after_shutdown(size_t size)
{
	int client, peer;
	connect_pair(&client, &peer);

	send(peer, "old", 3, 0);
	shutdown(peer, SHUT_WR);
	usleep(1000);

	check(send(client, sData, size, 0) == (ssize_t)size,
		"send() after shutdown()", size);
	check(read_all(client) == 3, "the client's read after shutdown()", size);
	shutdown(client, SHUT_WR);
	check(read_all(peer) == (ssize_t)size, "read after shutdown()", size);
	close(client);
	close(peer);
}


/*!	The server sends and closes; everything has to arrive, without an error. */
static void
test_read_after_close(size_t size)
{
	int client, peer;
	connect_pair(&client, &peer);

	check(send(client, "request", 7, 0) == 7, "send the request", size);
	check(recv(peer, sData, 7, MSG_WAITALL) == 7, "read the request", size);
	check(send(peer, sData, size, 0) == (ssize_t)size, "send the answer",
		size);
	close(peer);
	usleep(1000);
	check(read_all(client) == (ssize_t)size, "read the answer", size);
	close(client);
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


/*!	Data with an acknowledgement for something that was never sent isn't from the
	peer, and must not reset the connection.
*/
static void
test_wrong_acknowledgement(void)
{
	struct tcp_segment segment;
	int raw = raw_socket();
	int client, peer, error = 0;
	socklen_t length = sizeof(error);
	char byte;

	connect_pair(&client, &peer);
	check(capture_segment(raw, client, peer, &segment), "capture a segment", 1);
	check(recv(peer, &byte, 1, 0) == 1, "read the captured byte", 1);
	close(peer);
	usleep(1000);

	check(forge_segment(raw, segment, FLAG_ACK, 1000000, 4), "forge data", 4);
	usleep(50000);
	getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &length);
	errno = error;
	check(error == 0, "no reset for a wrong acknowledgement", 4);

	check(send(client, "x", 1, 0) == 1, "send() after the forged data", 1);
	check(wait_for_error(client) == ECONNRESET, "reset for the real data", 1);
	close(client);
	close(raw);
}


/*!	A close() that waits for its data to be sent ends with a reset. */
static void
test_linger(void)
{
	struct linger linger = {1, 5};
	struct timeval start, end;
	int client, peer, i, status;
	int closed[2], closing[2];
	char byte;
	long milliseconds;
	pid_t child;

	connect_pair(&client, &peer);
	setsockopt(peer, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));

	/* The client doesn't read, so that this can't all be sent. The send buffer
	   may be full before the client's buffer is, so go on until nothing has
	   moved for a while. */
	for (i = 0; i < 20; i++) {
		if (send(peer, sData, sizeof(sData), MSG_DONTWAIT) > 0)
			i = 0;
		else
			usleep(25000);
	}
	check(send(peer, sData, sizeof(sData), MSG_DONTWAIT) < 0,
		"fill the send buffer", sizeof(sData));

	pipe(closed);
	pipe(closing);
	child = fork();
	if (child == 0) {
		close(peer);
		close(closed[1]);
		read(closing[0], &byte, 1);
		usleep(1000000);
		send(client, "x", 1, 0);
		usleep(500000);
		_exit(0);
	}
	close(client);
	/* ours has to be the last descriptor of the socket */
	close(closed[1]);
	read(closed[0], &byte, 1);
	close(closed[0]);
	gettimeofday(&start, NULL);
	write(closing[1], "x", 1);
	close(peer);
	gettimeofday(&end, NULL);
	milliseconds = (end.tv_sec - start.tv_sec) * 1000
		+ (end.tv_usec - start.tv_usec) / 1000;
	check(milliseconds >= 100, "close() waits", milliseconds);
	check(milliseconds < 4000, "close() ends with the reset", milliseconds);
	close(closing[0]);
	close(closing[1]);
	waitpid(child, &status, 0);
}


int
main(void)
{
	static const size_t kSizes[] = {1, 1000, 30000};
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
			test_send_after_close(kSizes[i], 0, 0);
			test_send_after_close(kSizes[i], 1, 0);
			test_send_after_close(kSizes[i], 0, 5000);
			test_send_after_close(kSizes[i], 1, 5000);
			test_send_after_shutdown(kSizes[i]);
			test_read_after_close(kSizes[i]);
		}
	}

	test_wrong_acknowledgement();
	test_linger();

	printf("%d passed, %d failed\n", sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
