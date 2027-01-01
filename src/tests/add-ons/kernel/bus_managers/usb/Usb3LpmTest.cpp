/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "usb3_lpm.h"


static int sFailures = 0;


#define CHECK_EQ(actual, expected) \
	do { \
		uint32_t _a = (uint32_t)(actual); \
		uint32_t _e = (uint32_t)(expected); \
		if (_a != _e) { \
			fprintf(stderr, "FAIL %s:%d: %s == %lu, expected %lu\n", \
				__FILE__, __LINE__, #actual, \
				(unsigned long)_a, (unsigned long)_e); \
			sFailures++; \
		} \
	} while (0)


#define CHECK_TRUE(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: expected true: %s\n", \
				__FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


static void
TestParseValidBosDescriptor()
{
	// BOS header (5B) + USB 2.0 Extension cap (7B) + SuperSpeed cap (10B) = 22B
	const uint8_t bos[22] = {
		// BOS descriptor
		5, USB_DESCRIPTOR_BOS, 22, 0, 2,
		// USB 2.0 Extension capability (type 0x02)
		7, USB_DESCRIPTOR_DEVICE_CAPABILITY, 0x02, 0x02, 0x00, 0x00, 0x00,
		// SuperSpeed USB Device Capability (type 0x03)
		// bU1DevExitLat = 8 us, wU2DevExitLat = 0x0200 (512 us)
		10, USB_DESCRIPTOR_DEVICE_CAPABILITY, USB_CAP_TYPE_SUPERSPEED,
		0x00, 0x0e, 0x00, 0x01, 8, 0x00, 0x02
	};

	usb3_ss_cap cap;
	CHECK_TRUE(usb3_parse_bos_ss_cap(bos, sizeof(bos), &cap));
	CHECK_TRUE(cap.valid);
	CHECK_EQ(cap.u1_dev_exit_lat, 8);
	CHECK_EQ(cap.u2_dev_exit_lat, 512);
}


static void
TestParseMalformedBosDescriptors()
{
	usb3_ss_cap cap;

	// NULL / too short
	CHECK_TRUE(!usb3_parse_bos_ss_cap(NULL, 0, &cap));
	const uint8_t tiny[4] = { 4, USB_DESCRIPTOR_BOS, 4, 0 };
	CHECK_TRUE(!usb3_parse_bos_ss_cap(tiny, sizeof(tiny), &cap));

	// Zero-length capability must not infinite-loop
	const uint8_t zeroCap[8] = {
		5, USB_DESCRIPTOR_BOS, 8, 0, 1,
		0, USB_DESCRIPTOR_DEVICE_CAPABILITY, USB_CAP_TYPE_SUPERSPEED
	};
	CHECK_TRUE(!usb3_parse_bos_ss_cap(zeroCap, sizeof(zeroCap), &cap));

	// Truncated SuperSpeed capability (< 10 bytes)
	const uint8_t truncCap[12] = {
		5, USB_DESCRIPTOR_BOS, 12, 0, 1,
		7, USB_DESCRIPTOR_DEVICE_CAPABILITY, USB_CAP_TYPE_SUPERSPEED,
		0, 0, 0, 0
	};
	CHECK_TRUE(!usb3_parse_bos_ss_cap(truncCap, sizeof(truncCap), &cap));

	// wTotalLength exceeds buffer length
	const uint8_t overflowLen[15] = {
		5, USB_DESCRIPTOR_BOS, 200, 0, 1,
		10, USB_DESCRIPTOR_DEVICE_CAPABILITY, USB_CAP_TYPE_SUPERSPEED,
		0, 0x0e, 0, 1, 5, 0x00, 0x01
	};
	CHECK_TRUE(!usb3_parse_bos_ss_cap(overflowLen, sizeof(overflowLen), &cap));

	// Reserved exit latencies (> 10 us for U1, > 2047 us for U2) are clamped to 0
	const uint8_t reservedLat[15] = {
		5, USB_DESCRIPTOR_BOS, 15, 0, 1,
		10, USB_DESCRIPTOR_DEVICE_CAPABILITY, USB_CAP_TYPE_SUPERSPEED,
		0, 0x0e, 0, 1, 25, 0xff, 0x0f
	};
	CHECK_TRUE(usb3_parse_bos_ss_cap(reservedLat, sizeof(reservedLat), &cap));
	CHECK_EQ(cap.u1_dev_exit_lat, 0);
	CHECK_EQ(cap.u2_dev_exit_lat, 0);
}


static void
TestTimeoutCalculationBulkVsPeriodic()
{
	usb3_ss_cap cap;
	cap.valid = true;
	cap.u1_dev_exit_lat = 10;
	cap.u2_dev_exit_lat = 512;

	// Bulk-only device (e.g., Apple SD Card Reader / USB 3.0 storage):
	// U1 stays disabled to avoid active-I/O thrashing; host-initiated U2 is
	// enabled with at least the 16.4 ms floor (64 * 256 us).
	usb3_lpm_timeouts timeouts;
	usb3_compute_lpm_timeouts(&cap, false, &timeouts);
	CHECK_EQ(timeouts.u1_timeout, 0);
	CHECK_EQ(timeouts.u2_timeout, USB3_U2_MIN_TIMEOUT_UNITS);
	CHECK_TRUE(timeouts.u2_timeout <= USB3_U2_TIMEOUT_MAX);

	// Periodic (isochronous or interrupt) device: both U1 and U2 disabled.
	usb3_compute_lpm_timeouts(&cap, true, &timeouts);
	CHECK_EQ(timeouts.u1_timeout, 0);
	CHECK_EQ(timeouts.u2_timeout, 0);

	// Zero exit latencies (safety quirk): both disabled.
	cap.u1_dev_exit_lat = 0;
	cap.u2_dev_exit_lat = 0;
	usb3_compute_lpm_timeouts(&cap, false, &timeouts);
	CHECK_EQ(timeouts.u1_timeout, 0);
	CHECK_EQ(timeouts.u2_timeout, 0);
}


static void
TestBuildSetSelData()
{
	usb3_ss_cap cap;
	cap.valid = true;
	cap.u1_dev_exit_lat = 8;
	cap.u2_dev_exit_lat = 512;

	uint8_t sel[6];
	usb3_build_set_sel_data(&cap, sel);
	// u1sel = u1pel = 8 + 10 = 18
	CHECK_EQ(sel[0], 18);
	CHECK_EQ(sel[1], 18);
	// u2sel = u2pel = 512 + 512 = 1024 (0x0400 LE)
	CHECK_EQ(sel[2], 0x00);
	CHECK_EQ(sel[3], 0x04);
	CHECK_EQ(sel[4], 0x00);
	CHECK_EQ(sel[5], 0x04);
}


static void
TestPortPmscBitHelpers()
{
	uint32_t reg = 0xabcd0000U;
	reg = xhci_portpmsc_set_u1_timeout(reg, 0x28);
	CHECK_EQ(reg, 0xabcd0028U);
	reg = xhci_portpmsc_set_u2_timeout(reg, 0x08);
	CHECK_EQ(reg, 0xabcd0828U);
	reg = xhci_portpmsc_set_u1_timeout(reg, 0x00);
	CHECK_EQ(reg, 0xabcd0800U);
	reg = xhci_portpmsc_set_u2_timeout(reg, 0x00);
	CHECK_EQ(reg, 0xabcd0000U);
}


static void
TestPortScAllowsLpm()
{
	// Enabled port (CCS | PED | PP) allows LPM programming.
	uint32_t enabled = 0x00000203U;
	CHECK_TRUE(xhci_portsc_allows_lpm(enabled));

	// Regression test: masking with ~PS_CLEAR (0x80FF00F7) strips PS_PED,
	// which must not be passed to xhci_portsc_allows_lpm().
	const uint32_t kPsClear = 0x80FF00F7U;
	CHECK_TRUE(!xhci_portsc_allows_lpm(enabled & ~kPsClear));

	// Port under reset (PR set) or disabled (PED clear) must be rejected.
	CHECK_TRUE(!xhci_portsc_allows_lpm(enabled | XHCI_PORTSC_PR));
	CHECK_TRUE(!xhci_portsc_allows_lpm(enabled & ~XHCI_PORTSC_PED));
}


int
main()
{
	TestParseValidBosDescriptor();
	TestParseMalformedBosDescriptors();
	TestTimeoutCalculationBulkVsPeriodic();
	TestBuildSetSelData();
	TestPortPmscBitHelpers();
	TestPortScAllowsLpm();

	if (sFailures != 0) {
		fprintf(stderr, "Usb3LpmTest: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("Usb3LpmTest: all tests passed\n");
	return 0;
}
