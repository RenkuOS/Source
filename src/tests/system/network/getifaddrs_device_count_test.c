/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	getifaddrs() must work when the stack has more devices than interfaces.

	AF_LINK lists every device interface of the stack, AF_INET only the
	configured interfaces. getifaddrs() sized the buffer for all families by
	the AF_INET count, so with one device more (a device that was unplugged
	but is still in use, or one that is only monitored) the AF_LINK list
	failed with ENOBUFS, and with it getifaddrs() and every getaddrinfo()
	with AI_ADDRCONFIG.

	The test makes such a device without changing the network setup: it
	starts packet capture (SIOCSPACKETCAP) on a tunnel device name that is
	not in use, which creates the device without an interface for as long as
	the socket is open. It needs root and the tunnel network device add-on;
	without either it reports SKIP.

	Usage: getifaddrs_device_count_test
	Exit status: 0 pass, 1 fail, 2 skipped.
*/


#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s", condition ? "PASS" : "FAIL", what);
	if (!condition && errno != 0)
		printf(" (%s)", strerror(errno));
	printf("\n");
	if (!condition)
		sFailures++;
}


static int
count_interfaces(int family)
{
	struct ifconf config;
	int count = -1;
	int fd = socket(family, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	memset(&config, 0, sizeof(config));
	config.ifc_len = sizeof(config.ifc_value);
	if (ioctl(fd, SIOCGIFCOUNT, &config, sizeof(config)) == 0)
		count = config.ifc_value;
	close(fd);
	return count;
}


static int
count_entries(int* _linkEntries)
{
	struct ifaddrs* addresses;
	struct ifaddrs* current;
	int count = 0;

	*_linkEntries = 0;
	errno = 0;
	if (getifaddrs(&addresses) != 0)
		return -1;
	for (current = addresses; current != NULL; current = current->ifa_next) {
		count++;
		if (current->ifa_addr != NULL
			&& current->ifa_addr->sa_family == AF_LINK)
			(*_linkEntries)++;
	}
	freeifaddrs(addresses);
	return count;
}


int
main()
{
	struct ifreq request;
	struct addrinfo hints;
	struct addrinfo* info = NULL;
	int linkEntries;
	int entries;
	int inetCount;
	int linkCount;
	int capture;
	int error;
	int i;

	entries = count_entries(&linkEntries);
	inetCount = count_interfaces(AF_INET);
	linkCount = count_interfaces(AF_LINK);
	printf("before: AF_INET counts %d interfaces, AF_LINK %d devices, "
		"getifaddrs() %d entries (%d AF_LINK)\n", inetCount, linkCount,
		entries, linkEntries);
	check(entries >= 0, "getifaddrs() before the extra device");

	// make a device that has no interface
	capture = socket(AF_LINK, SOCK_DGRAM, 0);
	if (capture < 0) {
		printf("SKIP: no AF_LINK socket: %s\n", strerror(errno));
		return 2;
	}
	for (i = 0; i < 16; i++) {
		memset(&request, 0, sizeof(request));
		snprintf(request.ifr_name, sizeof(request.ifr_name), "tap/gifa%d", i);
		if (ioctl(capture, SIOCSPACKETCAP, &request, sizeof(request)) == 0)
			break;
	}
	if (i == 16) {
		printf("SKIP: could not start capturing on a tunnel device: %s\n",
			strerror(errno));
		close(capture);
		return 2;
	}

	inetCount = count_interfaces(AF_INET);
	linkCount = count_interfaces(AF_LINK);
	printf("with %s: AF_INET counts %d interfaces, AF_LINK %d devices\n",
		request.ifr_name, inetCount, linkCount);
	if (linkCount <= inetCount) {
		printf("SKIP: the stack does not have more devices than "
			"interfaces\n");
		close(capture);
		return 2;
	}

	entries = count_entries(&linkEntries);
	check(entries >= 0, "getifaddrs() with more devices than interfaces");
	if (entries >= 0) {
		printf("getifaddrs() %d entries (%d AF_LINK)\n", entries,
			linkEntries);
		errno = 0;
		check(linkEntries == linkCount,
			"getifaddrs() lists every device as an AF_LINK entry");
	}

	// what users see: a numeric lookup with AI_ADDRCONFIG
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_flags = AI_ADDRCONFIG;
	error = getaddrinfo("127.0.0.1", "9", &hints, &info);
	errno = 0;
	check(error == 0, "getaddrinfo(\"127.0.0.1\", AI_ADDRCONFIG)");
	if (error != 0)
		printf("  %s\n", gai_strerror(error));
	else
		freeaddrinfo(info);

	// A numeric IPv6 address must resolve even when the host has no
	// off-link IPv6 connectivity: AI_ADDRCONFIG filters name resolution
	// results, not addresses the user typed.
	info = NULL;
	error = getaddrinfo("::1", "9", &hints, &info);
	errno = 0;
	check(error == 0, "getaddrinfo(\"::1\", AI_ADDRCONFIG)");
	if (error != 0)
		printf("  %s\n", gai_strerror(error));
	else
		freeaddrinfo(info);

	close(capture);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
