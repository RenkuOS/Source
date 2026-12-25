/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	getaddrinfo() must order its results by RFC 6724 destination address
	selection (HaikuPorts #13800: yt-dlp looked hung because every
	connection waited out an IPv6 attempt first). A host whose only IPv6
	addresses are link-local or site-local has no usable source address for
	a global IPv6 destination, so the IPv4 address of a dual-stack name must
	come first; once the host has a global IPv6 source address for the
	destination, the IPv6 address comes first again (RFC 6724 rules 2, 5
	and 6 with the default policy table).

	The test name must be in the hosts file with one AAAA and one A record:
		2001:db8:1::1	rfc6724-dualstack.test
		192.0.2.1	rfc6724-dualstack.test
	(/boot/system/settings/network/hosts). The expected order follows from
	the source address the stack picks for the IPv6 destination (a connected
	UDP socket and getsockname()); pass "inet" or "inet6" as the second
	argument to state the expected first family explicitly.

	Without a global IPv6 address (QEMU user networking: fe80:: and fec0::
	only) IPv4 must come first. To test the other case:
		ifconfig /dev/net/virtio/0 inet6 2001:db8:1::15 prefixlen 64 alias
	then IPv6 must come first.

	Build: gcc -o getaddrinfo_rfc6724_order_test \
		getaddrinfo_rfc6724_order_test.c -lnetwork
	Usage: getaddrinfo_rfc6724_order_test [name [inet|inet6]]
	Exit status: 0 pass, 1 fail, 2 skipped (name not set up).
*/

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static const char*
family_name(int family)
{
	return family == AF_INET6 ? "inet6" : family == AF_INET ? "inet" : "?";
}


static void
print_address(const struct addrinfo* info)
{
	char buffer[INET6_ADDRSTRLEN];
	const void* address;

	if (info->ai_family == AF_INET6)
		address = &((const struct sockaddr_in6*)info->ai_addr)->sin6_addr;
	else
		address = &((const struct sockaddr_in*)info->ai_addr)->sin_addr;
	printf("  %s %s\n", family_name(info->ai_family),
		inet_ntop(info->ai_family, address, buffer, sizeof(buffer)));
}


/*!	Returns 1 when the stack has a source address for \a destination whose
	RFC 6724 scope and label match a global IPv6 destination: a global
	unicast address outside the special prefixes of the default policy table
	(not loopback, link-local, site-local fec0::/10, ULA fc00::/7, 6to4,
	Teredo or 6bone).
*/
static int
has_global_ipv6_source(const struct sockaddr_in6* destination)
{
	struct sockaddr_in6 target = *destination;
	struct sockaddr_in6 source;
	socklen_t length = sizeof(source);
	char buffer[INET6_ADDRSTRLEN];
	const uint8_t* a;
	int result = 0;
	int fd;

	fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (fd < 0)
		return 0;
	target.sin6_port = htons(9);
	if (connect(fd, (struct sockaddr*)&target, sizeof(target)) == 0
		&& getsockname(fd, (struct sockaddr*)&source, &length) == 0) {
		a = source.sin6_addr.s6_addr;
		printf("source for the IPv6 destination: %s\n",
			inet_ntop(AF_INET6, &source.sin6_addr, buffer, sizeof(buffer)));
		result = !IN6_IS_ADDR_UNSPECIFIED(&source.sin6_addr)
			&& !IN6_IS_ADDR_LOOPBACK(&source.sin6_addr)
			&& !IN6_IS_ADDR_LINKLOCAL(&source.sin6_addr)
			&& !IN6_IS_ADDR_SITELOCAL(&source.sin6_addr)
			&& !IN6_IS_ADDR_V4MAPPED(&source.sin6_addr)
			&& (a[0] & 0xfe) != 0xfc
			&& !(a[0] == 0x20 && a[1] == 0x02)
			&& !(a[0] == 0x20 && a[1] == 0x01 && a[2] == 0 && a[3] == 0)
			&& !(a[0] == 0x3f && a[1] == 0xfe);
	} else
		printf("no source for the IPv6 destination\n");
	close(fd);
	return result;
}


static struct addrinfo*
lookup(const char* name, int flags)
{
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	int error;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = flags;
	error = getaddrinfo(name, "443", &hints, &result);
	if (error != 0) {
		printf("getaddrinfo(%s): %s\n", name, gai_strerror(error));
		return NULL;
	}
	return result;
}


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


int
main(int argc, char** argv)
{
	const char* name = argc > 1 ? argv[1] : "rfc6724-dualstack.test";
	struct addrinfo* result;
	struct addrinfo* info;
	struct sockaddr_in6 destination;
	int haveInet = 0;
	int haveInet6 = 0;
	int expected;
	int count = 0;

	result = lookup(name, 0);
	if (result == NULL) {
		printf("SKIP: %s does not resolve; add it to the hosts file\n", name);
		return 2;
	}
	printf("getaddrinfo(%s):\n", name);
	for (info = result; info != NULL; info = info->ai_next) {
		print_address(info);
		count++;
		if (info->ai_family == AF_INET)
			haveInet = 1;
		else if (info->ai_family == AF_INET6 && !haveInet6) {
			haveInet6 = 1;
			memcpy(&destination, info->ai_addr, sizeof(destination));
		}
	}
	if (!haveInet || !haveInet6) {
		printf("SKIP: %s needs both an A and an AAAA record\n", name);
		freeaddrinfo(result);
		return 2;
	}

	if (argc > 2)
		expected = strcmp(argv[2], "inet6") == 0 ? AF_INET6 : AF_INET;
	else {
		expected = has_global_ipv6_source(&destination)
			? AF_INET6 : AF_INET;
	}
	printf("expected first family: %s\n", family_name(expected));

	check(result->ai_family == expected,
		"first result has the expected family (RFC 6724)");
	check(count == 2, "both addresses are returned, none dropped");
	freeaddrinfo(result);

	// The canonical name must stay on the head entry after reordering
	// (RFC 3493).
	result = lookup(name, AI_CANONNAME);
	check(result != NULL && result->ai_canonname != NULL
			&& strcmp(result->ai_canonname, name) == 0,
		"AI_CANONNAME is on the first entry after sorting");
	if (result != NULL)
		freeaddrinfo(result);

	// localhost: ::1 has the highest precedence of the default policy
	// table and a matching source, so it stays first.
	result = lookup("localhost", 0);
	check(result != NULL && result->ai_family == AF_INET6,
		"localhost resolves to ::1 first");
	if (result != NULL)
		freeaddrinfo(result);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
