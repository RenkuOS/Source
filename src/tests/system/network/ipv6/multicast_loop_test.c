/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * Test for IPV6_MULTICAST_LOOP (RFC 3493 5.2): two UDP sockets join a
 * link-local group on the first interface that is not a loopback one, and
 * one of them sends to the group. With the option at 1, its default, both
 * sockets must receive the datagram; with 0, neither may.
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>


static const char* kGroup = "ff02::114";
	// RFC 4727: for experiments
static const unsigned short kPort = 54321;


static unsigned
first_interface()
{
	struct if_nameindex* list = if_nameindex();
	unsigned index = 0;
	for (struct if_nameindex* i = list; i != NULL && i->if_index != 0; i++) {
		if (strstr(i->if_name, "loop") == NULL) {
			printf("interface %u: %s\n", i->if_index, i->if_name);
			index = i->if_index;
			break;
		}
	}
	if (list != NULL)
		if_freenameindex(list);
	return index;
}


static int
open_member(unsigned index)
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;

	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));

	struct sockaddr_in6 address;
	memset(&address, 0, sizeof(address));
	address.sin6_len = sizeof(address);
	address.sin6_family = AF_INET6;
	address.sin6_port = htons(kPort);
	if (bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0) {
		printf("bind: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	struct ipv6_mreq request;
	inet_pton(AF_INET6, kGroup, &request.ipv6mr_multiaddr);
	request.ipv6mr_interface = index;
	if (setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request,
			sizeof(request)) != 0) {
		printf("IPV6_JOIN_GROUP: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}


static int
count_received(int fd, const char* tag)
{
	int count = 0;
	struct pollfd poller = { fd, POLLIN, 0 };
	while (poll(&poller, 1, 500) > 0) {
		char buffer[64];
		ssize_t length = recv(fd, buffer, sizeof(buffer) - 1, 0);
		if (length < 0)
			break;
		buffer[length] = '\0';
		if (strcmp(buffer, tag) == 0)
			count++;
	}
	return count;
}


/*!	Sends one datagram to the group with IPV6_MULTICAST_LOOP at \a loop, or
	at its default if \a loop is negative, and checks who received it.
*/
static int
test_loop(unsigned index, int loop)
{
	int sender = open_member(index);
	int other = open_member(index);
	if (sender < 0 || other < 0)
		return 1;

	int failures = 0;
	if (loop >= 0 && setsockopt(sender, IPPROTO_IPV6, IPV6_MULTICAST_LOOP,
			&loop, sizeof(loop)) != 0) {
		printf("FAIL: setting IPV6_MULTICAST_LOOP to %d: %s\n", loop,
			strerror(errno));
		failures++;
	}

	int expected = loop != 0 ? 1 : 0;
	int value = -1;
	socklen_t length = sizeof(value);
	if (getsockopt(sender, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &value,
			&length) != 0) {
		printf("FAIL: getting IPV6_MULTICAST_LOOP: %s\n", strerror(errno));
		failures++;
	} else if (value != expected || length != sizeof(int)) {
		printf("FAIL: IPV6_MULTICAST_LOOP is %d, expected %d\n", value,
			expected);
		failures++;
	}

	char tag[32];
	snprintf(tag, sizeof(tag), "loop %d, team %d", loop, (int)getpid());

	struct sockaddr_in6 group;
	memset(&group, 0, sizeof(group));
	group.sin6_len = sizeof(group);
	group.sin6_family = AF_INET6;
	group.sin6_port = htons(kPort);
	group.sin6_scope_id = index;
	inet_pton(AF_INET6, kGroup, &group.sin6_addr);
	if (sendto(sender, tag, strlen(tag), 0, (struct sockaddr*)&group,
			sizeof(group)) < 0) {
		printf("FAIL: sendto: %s\n", strerror(errno));
		failures++;
	}

	int bySender = count_received(sender, tag);
	int byOther = count_received(other, tag);
	printf("IPV6_MULTICAST_LOOP %d: received by the sender %d, by the other "
		"socket %d (expected %d)\n", loop, bySender, byOther, expected);
	if (bySender != expected || byOther != expected)
		failures++;

	close(sender);
	close(other);
	return failures;
}


int
main()
{
	unsigned index = first_interface();
	if (index == 0) {
		printf("SKIP: no interface other than loopback\n");
		return 0;
	}

	int failures = 0;

	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	int invalid = 2;
	if (setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &invalid,
			sizeof(invalid)) == 0 || errno != EINVAL) {
		printf("FAIL: IPV6_MULTICAST_LOOP 2 was not refused with EINVAL\n");
		failures++;
	}
	close(fd);

	failures += test_loop(index, -1);
	failures += test_loop(index, 0);
	failures += test_loop(index, 1);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
