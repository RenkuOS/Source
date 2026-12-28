/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <arpa/inet.h>
#include <stdio.h>

#include "IPv6DadPacket.h"


static int sFailures = 0;


static void
check(ipv6_dad_event event, ipv6_dad_event expected, const char* what)
{
	if (event != expected) {
		printf("FAIL: %s: event %d instead of %d\n", what, event, expected);
		sFailures++;
	}
}


int
main()
{
	in6_addr tentative, other, router;
	inet_pton(AF_INET6, "2001:db8::50", &tentative);
	inet_pton(AF_INET6, "2001:db8::51", &other);
	inet_pton(AF_INET6, "fe80::1", &router);
	const in6_addr none = in6addr_any;

	uint8_t own[sizeof(nd_neighbor_solicit)];
	const ssize_t length = ipv6_dad_build_ns(own, sizeof(own), tentative);
	uint8_t foreign[sizeof(nd_neighbor_solicit)];
	ipv6_dad_build_ns(foreign, sizeof(foreign), other);

	check(ipv6_dad_event_for(own, length, none, tentative, own, length, false),
		IPV6_DAD_OWN_NS, "our own solicitation");
	check(ipv6_dad_event_for(own, length, none, tentative, own, length, true),
		IPV6_DAD_DUP_NS, "another host checks the same address");
	check(ipv6_dad_event_for(own, length, router, tentative, own, length, true),
		IPV6_DAD_IGNORE, "a router looks for the address");
	check(ipv6_dad_event_for(foreign, length, none, tentative, own, length,
		true), IPV6_DAD_IGNORE, "another address");

	nd_neighbor_advert advert = {};
	advert.nd_na_type = ND_NEIGHBOR_ADVERT;
	advert.nd_na_target = tentative;
	check(ipv6_dad_event_for((const uint8_t*)&advert, sizeof(advert), router,
		tentative, own, length, true), IPV6_DAD_DUP_NA, "the address is used");

	if (sFailures == 0)
		printf("IPv6DadPacketTest: all tests passed\n");
	return sFailures == 0 ? 0 : 1;
}
