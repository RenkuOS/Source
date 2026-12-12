/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that UDP multicast goes out of the interface IP_MULTICAST_IF
	chose, from that interface's address, and reaches another host on that
	link. Run it on two machines that share a link which is not the one
	their default route uses (or is, behind a gateway):

		receiver$ multicast_if_test receive <address on the shared link>
		sender$   multicast_if_test send <address on the shared link>

	The receiver exits with 0 once a datagram arrived from the address the
	sender named, or with 1 after 15 seconds without one.
*/


#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const char* kGroup = "239.255.77.77";
static const unsigned short kPort = 7777;


static int
usage(void)
{
	fprintf(stderr, "usage: multicast_if_test send|receive <interface "
		"address>\n");
	return 2;
}


static int
send_datagrams(struct in_addr interface)
{
	unsigned char ttl = 1;
	struct sockaddr_in group;
	char message[64];
	int i;

	int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &interface,
			sizeof(interface)) < 0) {
		perror("IP_MULTICAST_IF");
		return 1;
	}
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

	memset(&group, 0, sizeof(group));
	group.sin_family = AF_INET;
	group.sin_port = htons(kPort);
	group.sin_addr.s_addr = inet_addr(kGroup);

	snprintf(message, sizeof(message), "multicast_if_test %s",
		inet_ntoa(interface));
	for (i = 0; i < 10; i++) {
		if (sendto(fd, message, strlen(message), 0,
				(struct sockaddr*)&group, sizeof(group)) < 0) {
			perror("sendto");
			return 1;
		}
		sleep(1);
	}
	printf("sent 10 datagrams to %s:%u\n", kGroup, kPort);
	return 0;
}


static int
receive_datagram(struct in_addr interface)
{
	int on = 1;
	struct ip_mreq request;
	struct sockaddr_in address;
	struct pollfd pollInfo;

	int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(kPort);
	address.sin_addr.s_addr = INADDR_ANY;
	if (bind(fd, (struct sockaddr*)&address, sizeof(address)) < 0) {
		perror("bind");
		return 1;
	}

	request.imr_multiaddr.s_addr = inet_addr(kGroup);
	request.imr_interface = interface;
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request,
			sizeof(request)) < 0) {
		perror("IP_ADD_MEMBERSHIP");
		return 1;
	}

	pollInfo.fd = fd;
	pollInfo.events = POLLIN;
	while (poll(&pollInfo, 1, 15000) > 0) {
		char buffer[128];
		char expected[64];
		struct sockaddr_in from;
		socklen_t fromLength = sizeof(from);
		ssize_t length = recvfrom(fd, buffer, sizeof(buffer) - 1, 0,
			(struct sockaddr*)&from, &fromLength);
		if (length < 0) {
			perror("recvfrom");
			return 1;
		}
		buffer[length] = '\0';
		printf("received \"%s\" from %s\n", buffer, inet_ntoa(from.sin_addr));

		if (strncmp(buffer, "multicast_if_test ", 18) != 0)
			continue;
		snprintf(expected, sizeof(expected), "multicast_if_test %s",
			inet_ntoa(from.sin_addr));
		if (strcmp(buffer, expected) == 0) {
			printf("PASS: sent from the interface the sender chose\n");
			return 0;
		}
		printf("FAIL: the sender named another source address\n");
		return 1;
	}

	printf("FAIL: nothing arrived within 15 seconds\n");
	return 1;
}


int
main(int argc, char** argv)
{
	struct in_addr interface;

	if (argc != 3 || inet_aton(argv[2], &interface) == 0)
		return usage();

	if (strcmp(argv[1], "send") == 0)
		return send_datagrams(interface);
	if (strcmp(argv[1], "receive") == 0)
		return receive_datagram(interface);
	return usage();
}
