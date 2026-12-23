/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BNetworkAddress::PrefixLength() must count every set bit of an IPv6 mask,
	also in a byte that is only partly set (/52 used to come out as 48), and
	operator< must be a strict ordering for link level addresses of different
	lengths.
*/


#include <stdio.h>

#include <NetworkAddress.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


int
main()
{
	const int lengths[] = { 0, 1, 7, 8, 48, 52, 60, 63, 64, 100, 126, 127,
		128 };
	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		BNetworkAddress mask;
		mask.SetToMask(AF_INET6, lengths[i]);
		char what[96];
		snprintf(what, sizeof(what), "AF_INET6 mask /%d: PrefixLength() %d",
			lengths[i], (int)mask.PrefixLength());
		check(mask.PrefixLength() == lengths[i], what);
	}

	const int lengths4[] = { 0, 8, 20, 31, 32 };
	for (size_t i = 0; i < sizeof(lengths4) / sizeof(lengths4[0]); i++) {
		BNetworkAddress mask;
		mask.SetToMask(AF_INET, lengths4[i]);
		char what[96];
		snprintf(what, sizeof(what), "AF_INET mask /%d: PrefixLength() %d",
			lengths4[i], (int)mask.PrefixLength());
		check(mask.PrefixLength() == lengths4[i], what);
	}

	const uint8 six[6] = { 1, 2, 3, 4, 5, 6 };
	const uint8 eight[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	BNetworkAddress shorter;
	BNetworkAddress longer;
	shorter.SetToLinkLevel(six, sizeof(six));
	longer.SetToLinkLevel(eight, sizeof(eight));
	check(shorter < longer, "link level: 6 byte address < 8 byte address");
	check(!(longer < shorter),
		"link level: 8 byte address is not < 6 byte address");
	check(!(shorter < shorter), "link level: an address is not < itself");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
