/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks IPV6_MULTICAST_IF: that it takes and returns an interface index
	(RFC 3493 5.2), and sends multicast from a UDP and a raw socket out of
	the interface it chose:

		multicast_if6_test <interface name>

	It sets the option on both sockets, checks that getsockopt() returns
	the index and that an unknown index is refused, and then sends five
	datagrams to ff02::1 port 7777 from each socket, whose text names the
	interface. Capture on the links to see where they went out: they must
	leave only through the named interface, with a valid IPv6 header.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const char* kGroup = "ff02::1";
static const unsigned short kPort = 7777;
static const int kRawProtocol = 253;
	// RFC 3692: for experimentation and testing


static int
check_option(int fd, const char* name, unsigned int index)
{
	unsigned int value = ~0u;
	unsigned int unknown = 0x7fffffff;
	socklen_t length = sizeof(value);

	if (setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &unknown,
			sizeof(unknown)) == 0) {
		printf("FAIL: %s: unknown index %u accepted\n", name, unknown);
		return 1;
	}
	if (setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index,
			sizeof(index)) < 0) {
		printf("FAIL: %s: setsockopt(IPV6_MULTICAST_IF, %u): %s\n", name,
			index, strerror(errno));
		return 1;
	}
	if (getsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &value,
			&length) < 0) {
		printf("FAIL: %s: getsockopt(IPV6_MULTICAST_IF): %s\n", name,
			strerror(errno));
		return 1;
	}
	if (length != sizeof(value) || value != index) {
		printf("FAIL: %s: getsockopt(IPV6_MULTICAST_IF) returned %u, not "
			"%u\n", name, value, index);
		return 1;
	}

	printf("%s: IPV6_MULTICAST_IF set to and read back as %u\n", name,
		index);
	return 0;
}


static int
send_datagrams(int fd, const char* name, unsigned short port,
	const char* message)
{
	struct sockaddr_in6 group;
	int i;

	memset(&group, 0, sizeof(group));
	group.sin6_len = sizeof(group);
	group.sin6_family = AF_INET6;
	group.sin6_port = htons(port);
	inet_pton(AF_INET6, kGroup, &group.sin6_addr);

	for (i = 0; i < 5; i++) {
		if (sendto(fd, message, strlen(message), 0, (struct sockaddr*)&group,
				sizeof(group)) < 0) {
			printf("FAIL: %s: sendto: %s\n", name, strerror(errno));
			return 1;
		}
		usleep(200000);
	}

	printf("%s: sent 5 datagrams to %s\n", name, kGroup);
	return 0;
}


int
main(int argc, char** argv)
{
	char message[64];
	unsigned int index;
	int hops = 1;
	int udp;
	int raw;
	int failed = 0;

	if (argc != 2) {
		fprintf(stderr, "usage: multicast_if6_test <interface name>\n");
		return 2;
	}

	index = if_nametoindex(argv[1]);
	if (index == 0) {
		fprintf(stderr, "unknown interface %s\n", argv[1]);
		return 2;
	}
	printf("interface %s has index %u\n", argv[1], index);

	udp = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
	raw = socket(AF_INET6, SOCK_RAW, kRawProtocol);
	if (udp < 0 || raw < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(udp, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
	setsockopt(raw, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));

	failed |= check_option(udp, "udp", index);
	failed |= check_option(raw, "raw", index);
	if (failed)
		return 1;

	snprintf(message, sizeof(message), "multicast_if6_test udp %s",
		argv[1]);
	failed |= send_datagrams(udp, "udp", kPort, message);
	snprintf(message, sizeof(message), "multicast_if6_test raw %s",
		argv[1]);
	failed |= send_datagrams(raw, "raw", 0, message);

	if (!failed)
		printf("PASS (check the capture for where they went out)\n");
	return failed;
}
