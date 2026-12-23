/*
 * Copyright 2026, Thomas Lindell.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef XHCI_ROUTE_H
#define XHCI_ROUTE_H


#include <stdint.h>


/*!	The largest number of hubs between a root hub port and a device, which is
	also the number of 4 bit fields of a route string.
	(USB 3.2 § 8.9, XHCI 1.2 § 8.9.)
*/
#define XHCI_ROUTE_MAX_TIERS	5


/*!	Computes the route string of a device that is attached to the downstream
	port \a port (counted from 1) of a hub whose own route string is
	\a hubRoute. The route string of a device on a root hub port is 0, and
	so is \a hubRoute for a hub on a root hub port.

	Every hub between the root hub port and the device takes one 4 bit field,
	the hub next to the root hub the lowest one, and the field holds the
	number of the downstream port of that hub which leads to the device. A
	port number above 15 is entered as 15. (USB 3.2 § 8.9.)

	Returns false if \a port is 0 or if the hub is already five hubs away
	from the root hub port, in which case nothing can be attached to it.
*/
static inline bool
xhci_child_route(uint32_t hubRoute, uint32_t port, uint32_t* route)
{
	if (port == 0)
		return false;
	if (port > 15)
		port = 15;

	for (uint32_t tier = 0; tier < XHCI_ROUTE_MAX_TIERS; tier++) {
		if (((hubRoute >> (4 * tier)) & 0xf) == 0) {
			*route = hubRoute | (port << (4 * tier));
			return true;
		}
	}

	return false;
}


#endif	// XHCI_ROUTE_H
