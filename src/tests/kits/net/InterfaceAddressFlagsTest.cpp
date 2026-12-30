/*
 * Copyright 2026, Ian Dumych. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The network stack must keep the alias flags (IFAF_AUTO_CONFIGURED,
	IFAF_CONFIGURING) of every interface address, whatever its family: adding
	and setting an address stores them, and reading it back returns them.
	Other bits are not accepted from user space.

	BNetworkInterfaceSettings::IsAutoConfigure() must decide per family from
	these flags: an interface whose IPv4 address was configured automatically
	may still have a static IPv6 address, even though the interface as a whole
	is marked IFF_AUTO_CONFIGURED.

	It adds and removes documentation addresses on the loopback interface, so
	it must run as root.
*/


#include <stdio.h>
#include <string.h>

#include <net/if.h>

#include <Message.h>
#include <NetworkAddress.h>
#include <NetworkInterface.h>
#include <NetworkSettings.h>


using BNetworkKit::BNetworkInterfaceSettings;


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


static void
test_is_auto_configure(BNetworkInterface& interface)
{
	// Add an automatically configured IPv4 address and a static IPv6 one,
	// and mark the interface the way net_server does once DHCP has
	// configured it.
	BNetworkAddress local(AF_INET, "192.0.2.78");
	BNetworkInterfaceAddress address;
	address.SetAddress(local);
	address.SetFlags(IFAF_AUTO_CONFIGURED);
	status_t status = interface.AddAddress(address);
	check(status == B_OK, "add automatically configured 192.0.2.78");
	if (status != B_OK)
		return;

	BNetworkAddress local6(AF_INET6, "2001:db8::78");
	BNetworkInterfaceAddress address6;
	address6.SetAddress(local6);
	status = interface.AddAddress(address6);
	check(status == B_OK, "add static 2001:db8::78");

	uint32 oldFlags = interface.Flags();
	interface.SetFlags(oldFlags | IFF_AUTO_CONFIGURED);

	// The settings ask for automatic configuration of both families: the
	// addresses on the interface take precedence.
	BMessage message;
	message.AddString("device", interface.Name());
	BMessage ipv4;
	ipv4.AddString("family", "inet");
	ipv4.AddBool("auto_config", true);
	message.AddMessage("address", &ipv4);
	BMessage ipv6;
	ipv6.AddString("family", "inet6");
	ipv6.AddBool("auto_config", true);
	message.AddMessage("address", &ipv6);
	BNetworkInterfaceSettings settings(message);

	check(settings.IsAutoConfigure(AF_INET),
		"IPv4 with an automatically configured address is automatic");
	check(!settings.IsAutoConfigure(AF_INET6),
		"IPv6 with only static addresses is static, though the interface is "
		"IFF_AUTO_CONFIGURED");

	interface.SetFlags(oldFlags);
	check(interface.RemoveAddress(local) == B_OK, "remove 192.0.2.78");
	check(interface.RemoveAddress(local6) == B_OK, "remove 2001:db8::78");

	check(!settings.IsAutoConfigure(AF_INET),
		"IPv4 with only static addresses is static");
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
	test_is_auto_configure(interface);

	return sFailures == 0 ? 0 : 1;
}
