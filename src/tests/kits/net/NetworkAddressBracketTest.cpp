/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BNetworkAddress and BNetworkAddressResolver accept an IPv6 address in
	brackets, with or without a port ("[::1]:8080", "[::1]"), as URLs write it
	(RFC 3986 section 3.2.2), and "host:" with an empty port falls back to the
	given port. Brackets around anything but an IPv6 address are refused.
	Only numeric addresses are used, so no name server is needed.
	B_UNCONFIGURED_ADDRESS_FAMILIES lets it run without IPv6 configured.
*/


#include <stdio.h>
#include <string.h>

#include <NetworkAddress.h>
#include <String.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
test(int family, const char* host, uint16 port, const char* expected,
	uint32 flags = B_UNCONFIGURED_ADDRESS_FAMILIES)
{
	BNetworkAddress address(family, host, port, flags);
	BString string = address.InitCheck() == B_OK
		? address.ToString(true) : BString("(none)");
	char what[160];
	snprintf(what, sizeof(what), "%-8s \"%s\", port %u: %s, \"%s\"",
		family == AF_INET6 ? "AF_INET6" : family == AF_INET ? "AF_INET"
			: "any", host, port, strerror(address.InitCheck()),
		string.String());
	check(address.InitCheck() == B_OK && string == expected, what);
}


static void
test_rejected(int family, const char* host, uint16 port)
{
	BNetworkAddress address(family, host, port, B_NO_ADDRESS_RESOLUTION);
	char what[160];
	snprintf(what, sizeof(what), "%-8s \"%s\", port %u is rejected: %s",
		family == AF_INET ? "AF_INET" : "any", host, port,
		strerror(address.InitCheck()));
	check(address.InitCheck() != B_OK, what);
}


int
main()
{
	test(AF_INET6, "[::1]:8080", 0, "[::1]:8080");
	test(AF_INET6, "[::1]", 0, "::1");
	test(AF_INET6, "[::1]", 99, "[::1]:99");
	test(AF_INET6, "[fe80::1]:22", 0, "[fe80::1]:22");
	test(AF_UNSPEC, "[::1]:8080", 0, "[::1]:8080");

	// What already worked must keep working.
	test(AF_INET6, "::1", 0, "::1");
	test(AF_INET, "127.0.0.1:8080", 0, "127.0.0.1:8080");
	test(AF_INET, "127.0.0.1", 80, "127.0.0.1:80");

	// Brackets are only for IPv6 addresses (RFC 3986 section 3.2.2).
	test_rejected(AF_INET, "[127.0.0.1]", 80);
	test_rejected(AF_INET, "[127.0.0.1]:8080", 0);
	test_rejected(AF_UNSPEC, "[127.0.0.1]", 80);

	// An empty port falls back to the given one.
	test(AF_INET, "127.0.0.1:", 99, "127.0.0.1:99");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
