/*
 * Copyright 2026, Thomas Lindell.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "xhci_route.h"

#include <stdio.h>


static int sFailures = 0;
static int sTests = 0;


#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
			sFailures++; \
		} \
	} while (0)


static void
test_a_device_on_a_hub_on_a_root_port_has_its_port_as_route()
{
	// The case of RenkuOS issue 1447: the hub is on root hub port 1 and the
	// device on port 3 of the hub. The route is the port of the device, 3,
	// and not the port of the hub, 1.
	uint32_t route = 0;
	CHECK(xhci_child_route(0, 3, &route));
	CHECK(route == 0x3);
}


static void
test_every_hub_adds_a_field_above_the_ones_before_it()
{
	// A device on port 4 of a hub that is on port 2 of a hub on a root port.
	uint32_t hub = 0;
	uint32_t route = 0;
	CHECK(xhci_child_route(0, 2, &hub));
	CHECK(hub == 0x2);
	CHECK(xhci_child_route(hub, 4, &route));
	CHECK(route == 0x42);
}


static void
test_five_hubs_fill_the_route()
{
	uint32_t route = 0;
	for (uint32_t tier = 1; tier <= XHCI_ROUTE_MAX_TIERS; tier++)
		CHECK(xhci_child_route(route, tier, &route));
	CHECK(route == 0x54321);
}


static void
test_nothing_can_be_attached_behind_the_fifth_hub()
{
	uint32_t route = 0xdead;
	CHECK(!xhci_child_route(0x54321, 1, &route));
	CHECK(route == 0xdead);
}


static void
test_a_port_above_15_is_entered_as_15()
{
	uint32_t route = 0;
	CHECK(xhci_child_route(0, 16, &route));
	CHECK(route == 0xf);
	CHECK(xhci_child_route(0x1, 255, &route));
	CHECK(route == 0xf1);
}


static void
test_there_is_no_port_0()
{
	uint32_t route = 0xdead;
	CHECK(!xhci_child_route(0x1, 0, &route));
	CHECK(route == 0xdead);
}


#define RUN(test) \
	do { \
		int before = sFailures; \
		test(); \
		sTests++; \
		printf("%s %s\n", sFailures == before ? "ok  " : "FAIL", #test); \
	} while (0)


int
main()
{
	RUN(test_a_device_on_a_hub_on_a_root_port_has_its_port_as_route);
	RUN(test_every_hub_adds_a_field_above_the_ones_before_it);
	RUN(test_five_hubs_fill_the_route);
	RUN(test_nothing_can_be_attached_behind_the_fifth_hub);
	RUN(test_a_port_above_15_is_entered_as_15);
	RUN(test_there_is_no_port_0);

	printf("%d tests, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
