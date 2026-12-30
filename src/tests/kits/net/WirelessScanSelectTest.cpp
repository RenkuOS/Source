/*
 * Copyright 2026, Lionel Touati. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for strongest-BSSID selection when looking up a wireless
 * network by SSID across multi-AP / mesh scan results. Build & run with:
 *   c++ -std=c++98 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I../../../kits/network/libnetapi WirelessScanSelectTest.cpp \
 *       -o /tmp/wireless_scan_select_test && /tmp/wireless_scan_select_test
 */

#include <stdio.h>
#include <stdint.h>

#include "WirelessScanSelect.h"


static int sFailures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


static void
test_stronger_signal_wins_regardless_of_order()
{
	// Stronger candidate beats weaker current best.
	CHECK(is_better_wireless_candidate(86, 5200, 68, 2437) == true);
	CHECK(is_better_wireless_candidate(116, 2437, 42, 5200) == true);

	// Weaker candidate does not displace stronger current best.
	CHECK(is_better_wireless_candidate(42, 5200, 116, 2437) == false);
	CHECK(is_better_wireless_candidate(68, 2437, 86, 5200) == false);
}


static void
test_nonzero_signal_beats_zero_and_negative()
{
	CHECK(is_better_wireless_candidate(54, 5200, 0, 5200) == true);
	CHECK(is_better_wireless_candidate(0, 5200, 54, 5200) == false);
	CHECK(is_better_wireless_candidate(10, 2412, -10, 5200) == true);
	CHECK(is_better_wireless_candidate(-10, 5200, 10, 2412) == false);
}


static void
test_equal_signal_prefers_5ghz()
{
	// Equal RSSI: 5 GHz beats 2.4 GHz.
	CHECK(is_better_wireless_candidate(68, 5200, 68, 2437) == true);
	// Equal RSSI: 2.4 GHz must not displace 5 GHz.
	CHECK(is_better_wireless_candidate(68, 2437, 68, 5200) == false);
	// Equal RSSI and same band: keep first (deterministic).
	CHECK(is_better_wireless_candidate(68, 5240, 68, 5200) == false);
	CHECK(is_better_wireless_candidate(68, 2462, 68, 2437) == false);
}


static void
test_mesh_scan_selection()
{
	struct Entry {
		int id;
		int8_t rssi;
		uint16_t freq;
	};
	// Mirrors live multi-AP mesh scan where the weakest node appears first
	// and the strongest 5 GHz node appears last.
	const Entry scan[] = {
		{ 1, 50, 2422 },
		{ 2, 68, 2437 },
		{ 3, 54, 5200 },
		{ 4, 86, 5500 },
	};

	int bestIdx = 0;
	for (size_t i = 1; i < sizeof(scan) / sizeof(scan[0]); i++) {
		if (is_better_wireless_candidate(scan[i].rssi, scan[i].freq,
				scan[bestIdx].rssi, scan[bestIdx].freq)) {
			bestIdx = (int)i;
		}
	}
	CHECK(scan[bestIdx].id == 4);
}


int
main()
{
	test_stronger_signal_wins_regardless_of_order();
	test_nonzero_signal_beats_zero_and_negative();
	test_equal_signal_prefers_5ghz();
	test_mesh_scan_selection();

	if (sFailures > 0) {
		fprintf(stderr, "WirelessScanSelectTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("WirelessScanSelectTest: all tests passed\n");
	return 0;
}
