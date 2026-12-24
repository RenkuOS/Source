/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BNetworkAddress must never claim, copy or parse more than its
	sockaddr_storage holds: Unflatten() rejects a length field larger than the
	data, and an AF_LINK address whose own lengths do not fit; a link level
	address string longer than fits is rejected and the host name is the whole
	input; a constructor whose lookup fails leaves the address unset;
	Equals() compares no more than the storage.
	Run it with libroot_debug.so and MALLOC_DEBUG=g to catch overruns.
*/


#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <net/if_dl.h>
#include <sys/socket.h>

#include <NetworkAddress.h>
#include <String.h>
#include <TypeConstants.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
test_unflatten_length(size_t size)
{
	uint8 raw[sizeof(sockaddr_storage)];
	memset(raw, 0, sizeof(raw));
	raw[0] = 255;
		// ss_len, more than the data and the storage
	raw[1] = AF_INET;

	BNetworkAddress address;
	status_t status = address.Unflatten(B_NETWORK_ADDRESS_TYPE, raw, size);
	char what[128];
	snprintf(what, sizeof(what), "Unflatten() of %d bytes with ss_len 255 is"
		" rejected (%s, Length() %d)", (int)size, strerror(status),
		(int)address.Length());
	check(status != B_OK, what);
	check(address.Length() <= sizeof(sockaddr_storage),
		"  and Length() stays within the storage");

	BNetworkAddress copy;
	copy = address;
	check(copy.Length() == address.Length(), "  and it copies safely");
}


static void
test_unflatten_link()
{
	// An AF_LINK address whose ss_len covers only the header, but whose
	// sdl_alen claims 16 bytes after it.
	uint8 raw[sizeof(sockaddr_storage)];
	memset(raw, 0, sizeof(raw));
	sockaddr_dl& link = *(sockaddr_dl*)raw;
	link.sdl_len = 2;
	link.sdl_family = AF_LINK;
	link.sdl_alen = 16;

	BNetworkAddress address;
	status_t status = address.Unflatten(B_NETWORK_ADDRESS_TYPE, raw,
		sizeof(raw));
	char what[128];
	snprintf(what, sizeof(what), "Unflatten() of an AF_LINK address with"
		" ss_len 2 and sdl_alen 16 is rejected (%s)", strerror(status));
	check(status != B_OK, what);
	check(address.LinkLevelAddressLength() + offsetof(sockaddr_dl, sdl_data)
			<= sizeof(sockaddr_storage),
		"  and LinkLevelAddressLength() stays within the storage");

	// A valid one still works.
	const uint8 mac[6] = { 0x00, 0x1b, 0x21, 0x0a, 0xbc, 0xde };
	BNetworkAddress good;
	good.SetToLinkLevel(mac, sizeof(mac));
	char flat[sizeof(sockaddr_storage)];
	good.Flatten(flat, sizeof(flat));
	BNetworkAddress back;
	check(back.Unflatten(B_NETWORK_ADDRESS_TYPE, flat, good.FlattenedSize())
			== B_OK && back == good,
		"a valid AF_LINK address survives Flatten() and Unflatten()");
}


static void
test_link_string(int octets, bool accepted)
{
	BString text;
	for (int i = 0; i < octets; i++) {
		char hex[4];
		snprintf(hex, sizeof(hex), i > 0 ? ":%02x" : "%02x", (i + 16) & 0xff);
		text << hex;
	}

	BNetworkAddress* address = new BNetworkAddress;
	status_t status = address->SetTo(AF_LINK, text.String(), (uint16)0);
	char what[128];
	snprintf(what, sizeof(what), "AF_LINK string of %d octets is %s (%s,"
		" length %d)", octets, accepted ? "accepted" : "rejected",
		strerror(status), (int)address->LinkLevelAddressLength());
	check((status == B_OK) == accepted
		&& (!accepted || (int)address->LinkLevelAddressLength() == octets),
		what);
	if (accepted) {
		check(address->HostName() == text,
			"  and HostName() is the whole input");
	}
	delete address;
}


static void
test_equals_length()
{
	// The writable sockaddr lets a caller set any length. On the heap, so
	// that the guarded heap catches a comparison past the storage.
	BNetworkAddress* first = new BNetworkAddress;
	BNetworkAddress* second = new BNetworkAddress;
	BNetworkAddress* addresses[] = { first, second };
	for (int i = 0; i < 2; i++) {
		sockaddr& address = *addresses[i];
		address.sa_len = 255;
		address.sa_family = AF_UNIX;
	}
	check(first->Equals(*second),
		"Equals() of two addresses with ss_len 255 compares within the"
		" storage");
	delete first;
	delete second;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
		// the unfixed library can hang or crash part way

	test_unflatten_length(16);
	test_unflatten_length(32);
	test_unflatten_length(sizeof(sockaddr_storage));
	test_unflatten_link();
	test_equals_length();

	const size_t maxOctets = sizeof(sockaddr_storage)
		- offsetof(sockaddr_dl, sdl_data);
	test_link_string(6, true);
	test_link_string(maxOctets, true);
	test_link_string(maxOctets + 1, false);
	test_link_string(125, false);
	test_link_string(200, false);

	BNetworkAddress failed(AF_INET, "not an address", 7,
		B_NO_ADDRESS_RESOLUTION);
	check(failed.InitCheck() != B_OK && failed.Family() == AF_UNSPEC,
		"a constructor whose lookup fails leaves the address unset");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
