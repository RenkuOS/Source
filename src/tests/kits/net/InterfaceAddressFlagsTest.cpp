/*
 * Copyright 2026, Ian Dumych. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The network stack must keep the alias flags (IFAF_AUTO_CONFIGURED,
	IFAF_CONFIGURING) of every interface address, whatever its family: adding
	and setting an address stores them, and reading it back returns them.
	Other bits are not accepted from user space.

	It adds and removes documentation addresses on the loopback interface, so
	it must run as root.
*/


#include <stdio.h>
#include <string.h>

#include <net/if.h>

#include <NetworkAddress.h>
#include <NetworkInterface.h>


static const char* kInterface = "loop";

static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static bool
get_flags(BNetworkInterface& interface, const BNetworkAddress& local,
	uint32& flags)
{
	int32 index = interface.FindAddress(local);
	BNetworkInterfaceAddress address;
	if (index < 0 || interface.GetAddressAt(index, address) != B_OK)
		return false;

	flags = address.Flags();
	return true;
}


static void
test_family(BNetworkInterface& interface, int family, const char* text)
{
	char what[128];
	BNetworkAddress local(family, text);

	BNetworkInterfaceAddress address;
	address.SetAddress(local);
	address.SetFlags(IFAF_AUTO_CONFIGURED);
	status_t status = interface.AddAddress(address);
	snprintf(what, sizeof(what), "%s: add with IFAF_AUTO_CONFIGURED: %s",
		text, strerror(status));
	check(status == B_OK, what);
	if (status != B_OK)
		return;

	uint32 flags = 0;
	bool found = get_flags(interface, local, flags);
	snprintf(what, sizeof(what), "%s: read back flags %#" B_PRIx32, text,
		flags);
	check(found && flags == IFAF_AUTO_CONFIGURED, what);

	address.SetFlags(IFAF_CONFIGURING);
	status = interface.SetAddress(address);
	flags = 0;
	found = get_flags(interface, local, flags);
	snprintf(what, sizeof(what), "%s: set IFAF_CONFIGURING (%s), read back "
		"%#" B_PRIx32, text, strerror(status), flags);
	check(status == B_OK && found && flags == IFAF_CONFIGURING, what);

	address.SetFlags(0);
	status = interface.SetAddress(address);
	flags = 1;
	found = get_flags(interface, local, flags);
	snprintf(what, sizeof(what), "%s: set without flags (%s), read back "
		"%#" B_PRIx32, text, strerror(status), flags);
	check(status == B_OK && found && flags == 0, what);

	address.SetFlags(0xffffffff);
	status = interface.SetAddress(address);
	flags = 0;
	found = get_flags(interface, local, flags);
	snprintf(what, sizeof(what), "%s: set all bits (%s), only the alias "
		"flags are kept: %#" B_PRIx32, text, strerror(status), flags);
	check(status == B_OK && found
		&& flags == (IFAF_AUTO_CONFIGURED | IFAF_CONFIGURING), what);

	status = interface.RemoveAddress(local);
	snprintf(what, sizeof(what), "%s: remove: %s", text, strerror(status));
	check(status == B_OK, what);
}


int
main()
{
	BNetworkInterface interface(kInterface);
	if (!interface.Exists()) {
		printf("FAIL no interface \"%s\"\n", kInterface);
		return 1;
	}

	test_family(interface, AF_INET, "192.0.2.77");
	test_family(interface, AF_INET6, "2001:db8::77");

	return sFailures == 0 ? 0 : 1;
}
