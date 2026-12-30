/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A socket can receive a multicast group from several sources. Adding the
	second one failed with EADDRINUSE. A group joined for every source cannot
	be joined again, nor for one source.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>


static int
change(int fd, int option, const char* source)
{
	struct ip_mreq_source request;
	memset(&request, 0, sizeof(request));
	request.imr_multiaddr.s_addr = inet_addr("232.1.1.1");
	request.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
	request.imr_sourceaddr.s_addr = inet_addr(source);
	return setsockopt(fd, IPPROTO_IP, option, &request, sizeof(request)) == 0
		? 0 : errno;
}


static int
check(const char* what, int error, int expected)
{
	if (error == expected)
		return 0;
	printf("FAIL: %s: %s, expected %s\n", what, strerror(error),
		strerror(expected));
	return 1;
}


int
main(void)
{
	struct ip_mreq group;
	int failures = 0;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 2;
	}

	failures += check("add the first source",
		change(fd, IP_ADD_SOURCE_MEMBERSHIP, "192.0.2.1"), 0);
	failures += check("add the second source",
		change(fd, IP_ADD_SOURCE_MEMBERSHIP, "192.0.2.2"), 0);
	failures += check("add the second source again",
		change(fd, IP_ADD_SOURCE_MEMBERSHIP, "192.0.2.2"), EADDRNOTAVAIL);
	failures += check("drop the first source",
		change(fd, IP_DROP_SOURCE_MEMBERSHIP, "192.0.2.1"), 0);
	failures += check("drop the second source",
		change(fd, IP_DROP_SOURCE_MEMBERSHIP, "192.0.2.2"), 0);
	failures += check("drop a source of a group that was left",
		change(fd, IP_DROP_SOURCE_MEMBERSHIP, "192.0.2.2"), EADDRNOTAVAIL);

	memset(&group, 0, sizeof(group));
	group.imr_multiaddr.s_addr = inet_addr("232.1.1.1");
	group.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
	failures += check("join for every source", setsockopt(fd, IPPROTO_IP,
		IP_ADD_MEMBERSHIP, &group, sizeof(group)) == 0 ? 0 : errno, 0);
	failures += check("join twice", setsockopt(fd, IPPROTO_IP,
		IP_ADD_MEMBERSHIP, &group, sizeof(group)) == 0 ? 0 : errno,
		EADDRINUSE);
	failures += check("add a source to every source",
		change(fd, IP_ADD_SOURCE_MEMBERSHIP, "192.0.2.1"), EINVAL);

	if (failures == 0)
		printf("multicast_source_test: all tests passed\n");
	return failures == 0 ? 0 : 1;
}
