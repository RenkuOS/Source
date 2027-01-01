/*
 * Copyright 2027, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Tests for tablet button/switch collection and HID report lifetime, run
	in userland on top of the real HID parser.

	Build and run (from the top of the source tree):
		S=src/add-ons/kernel/drivers/input/hid_shared
		T=src/tests/add-ons/kernel/drivers/input/hid_shared
		g++ -std=gnu++17 -DUSERLAND_HID -I $S \
			-I src/bin/hid_decode -I headers/os/drivers \
			-I headers/os/interface -I headers/os/support \
			-I headers/private/input -I headers/private/drivers \
			-I headers/private/kernel -I headers/private \
			$S/TabletItemCollector.cpp \
			$S/HIDCollection.cpp $S/HIDParser.cpp $S/HIDReport.cpp \
			$S/HIDReportItem.cpp $S/HIDWriter.cpp \
			$T/TabletItemCollectorTest.cpp \
			-o TabletItemCollectorTest
		./TabletItemCollectorTest
*/


#include "TabletItemCollector.h"

#include "HIDCollection.h"
#include "HIDParser.h"
#include "HIDReport.h"
#include "HIDReportItem.h"

#include <stdio.h>
#include <string.h>
#include <usb/USB_hid.h>
#include <usb/USB_hid_page_digitizers.h>
#include <usb/USB_hid_page_generic_desktop.h>

#include <vector>


typedef std::vector<uint8> Packet;


// Recorded from the lab guest: QEMU usb-tablet, 0627:0001, 74 bytes.
// Five buttons, padding, X, Y, wheel.
static const uint8 kQemuUsbTabletDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09,
	0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01,
	0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
	0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x35, 0x00, 0x46, 0xff, 0x7f,
	0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0x05, 0x01, 0x09, 0x38, 0x15, 0x81,
	0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0
};

// Digitizer pen: tip, barrel, invert, eraser, in-range, X, Y.
static const uint8 kPenDescriptor[] = {
	0x05, 0x0d, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x20, 0xa1, 0x00, 0x09,
	0x42, 0x09, 0x44, 0x09, 0x3c, 0x09, 0x45, 0x09, 0x32, 0x15, 0x00,
	0x25, 0x01, 0x75, 0x01, 0x95, 0x05, 0x81, 0x02, 0x95, 0x03, 0x81,
	0x03, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff,
	0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0xc0
};

// Twenty button fields that all reuse usage 1: more items than fButtons.
static const uint8 kTwentyButtonsDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05,
	0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01, 0x95, 0x14,
	0x75, 0x01, 0x81, 0x02, 0x95, 0x04, 0x75, 0x01, 0x81, 0x03, 0x05,
	0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75,
	0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0xc0
};

// Touch screen whose finger reports eight tip switches.
static const uint8 kEightFingerDescriptor[] = {
	0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x09, 0x22, 0xa1, 0x02,
	0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
	0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x26, 0xff,
	0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0xc0
};

// Button page usage 0, then button 1. Usage 0 is not a button.
static const uint8 kButtonUsageZeroDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x09, 0x00, 0x09, 0x01, 0x15, 0x00, 0x25, 0x01,
	0x95, 0x02, 0x75, 0x01, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff,
	0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0xc0
};


class TabletFixture {
public:
	TabletFixture(const uint8* descriptor, size_t length)
		:
		fParser(NULL),
		fReport(NULL)
	{
		if (fParser.ParseReportDescriptor(descriptor, length) != B_OK) {
			fprintf(stderr, "descriptor does not parse\n");
			abort();
		}

		HIDCollection* collection
			= fParser.RootCollection()->ChildAtFlat(COLLECTION_APPLICATION, 0);
		if (collection == NULL) {
			fprintf(stderr, "descriptor has no application collection\n");
			abort();
		}

		std::vector<HIDReport*> reports(
			fParser.CountReports(HID_REPORT_TYPE_INPUT));
		uint32 reportCount = 0;
		collection->BuildReportList(HID_REPORT_TYPE_INPUT, reports.data(),
			reportCount);
		if (reportCount == 0) {
			fprintf(stderr, "descriptor has no input report\n");
			abort();
		}

		fReport = reports[0];
		collect_tablet_items(*fReport, fLists);
	}

	HIDReport& Report() { return *fReport; }
	const tablet_item_lists& Lists() const { return fLists; }

	void Receive(Packet packet)
	{
		fLastPacket = packet;
		fParser.SetReport(B_OK, fLastPacket.data(), packet.size());
	}

private:
	HIDParser			fParser;
	HIDReport*			fReport;
	tablet_item_lists	fLists;
	Packet				fLastPacket;
};


static int sFailedChecks = 0;
static int sFailedTests = 0;
static int sPassedTests = 0;


#define CHECK_EQUAL(expected, actual)										\
	do {																	\
		long long expectedValue = (expected);								\
		long long actualValue = (actual);									\
		if (expectedValue != actualValue) {									\
			printf("    %s:%d: expected %s == %lld, got %lld\n", __FILE__,	\
				__LINE__, #actual, expectedValue, actualValue);				\
			sFailedChecks++;												\
		}																	\
	} while (false)

#define CHECK_TRUE(condition)												\
	do {																	\
		if (!(condition)) {													\
			printf("    %s:%d: expected %s\n", __FILE__, __LINE__,			\
				#condition);												\
			sFailedChecks++;												\
		}																	\
	} while (false)

#define RUN_TEST(test)														\
	do {																	\
		int failedBefore = sFailedChecks;									\
		test();																\
		if (sFailedChecks == failedBefore) {								\
			printf("PASS  %s\n", #test);									\
			sPassedTests++;													\
		} else {															\
			printf("FAIL  %s\n", #test);									\
			sFailedTests++;													\
		}																	\
	} while (false)


static uint32
button_bits(const tablet_item_lists& lists)
{
	uint32 buttons = 0;
	for (uint32 i = 0; i < lists.buttonCount; i++) {
		HIDReportItem* button = lists.buttons[i];
		if (button->Extract() == B_OK && button->Valid())
			buttons |= (button->Data() & 1) << (button->UsageID() - 1);
	}
	return buttons;
}


static uint32
switch_bits(const tablet_item_lists& lists)
{
	uint32 switches = 0;
	for (uint32 i = 0; i < lists.switchCount; i++) {
		HIDReportItem* item = lists.switches[i];
		if (item->Extract() == B_OK && item->Valid()) {
			switches |= (item->Data() & 1)
				<< (item->UsageID() - B_HID_UID_DIG_TIP_SWITCH);
		}
	}
	return switches;
}


static void
qemu_usb_tablet_collects_five_buttons()
{
	TabletFixture tablet(kQemuUsbTabletDescriptor,
		sizeof(kQemuUsbTabletDescriptor));

	CHECK_EQUAL(5, tablet.Lists().buttonCount);
	CHECK_EQUAL(0, tablet.Lists().switchCount);
	CHECK_EQUAL(1, tablet.Lists().buttons[0]->UsageID());
	CHECK_EQUAL(5, tablet.Lists().buttons[4]->UsageID());

	tablet.Receive(Packet{0x01, 0x00, 0x00, 0x00, 0x00, 0x00});
	CHECK_EQUAL(1, button_bits(tablet.Lists()));

	tablet.Receive(Packet{0x05, 0x00, 0x10, 0x00, 0x20, 0x00});
	CHECK_EQUAL(5, button_bits(tablet.Lists()));

	tablet.Receive(Packet{0x10, 0x00, 0x10, 0x00, 0x20, 0x00});
	CHECK_EQUAL(0x10, button_bits(tablet.Lists()));
}


static void
pen_collects_tip_barrel_and_eraser()
{
	TabletFixture pen(kPenDescriptor, sizeof(kPenDescriptor));

	CHECK_EQUAL(0, pen.Lists().buttonCount);
	CHECK_EQUAL(3, pen.Lists().switchCount);
	CHECK_EQUAL(B_HID_UID_DIG_TIP_SWITCH, pen.Lists().switches[0]->UsageID());
	CHECK_EQUAL(B_HID_UID_DIG_BARREL_SWITCH, pen.Lists().switches[1]->UsageID());
	CHECK_EQUAL(B_HID_UID_DIG_ERASER, pen.Lists().switches[2]->UsageID());

	// tip + barrel, invert, eraser, in range
	pen.Receive(Packet{0x13, 0x00, 0x00, 0x00, 0x00});
	CHECK_EQUAL(0x05, switch_bits(pen.Lists()));
}


static void
twenty_buttons_do_not_overflow_the_array()
{
	TabletFixture tablet(kTwentyButtonsDescriptor,
		sizeof(kTwentyButtonsDescriptor));

	CHECK_TRUE(tablet.Lists().buttonCount <= B_MAX_MOUSE_BUTTONS);
	CHECK_EQUAL(B_MAX_MOUSE_BUTTONS, tablet.Lists().buttonCount);
	CHECK_EQUAL(1, tablet.Lists().buttons[0]->UsageID());
	CHECK_EQUAL(1,
		tablet.Lists().buttons[B_MAX_MOUSE_BUTTONS - 1]->UsageID());
}


static void
eight_tip_switches_do_not_overflow_the_array()
{
	TabletFixture touch(kEightFingerDescriptor, sizeof(kEightFingerDescriptor));

	CHECK_TRUE(touch.Lists().switchCount <= B_MAX_DIGITIZER_SWITCHES);
	CHECK_EQUAL(B_MAX_DIGITIZER_SWITCHES, touch.Lists().switchCount);
}


static void
button_usage_zero_is_ignored()
{
	TabletFixture tablet(kButtonUsageZeroDescriptor,
		sizeof(kButtonUsageZeroDescriptor));

	CHECK_EQUAL(1, tablet.Lists().buttonCount);
	CHECK_EQUAL(1, tablet.Lists().buttons[0]->UsageID());
}


static void
parser_releases_report_items()
{
	HIDParser parser(NULL);
	if (parser.ParseReportDescriptor(kQemuUsbTabletDescriptor,
			sizeof(kQemuUsbTabletDescriptor)) != B_OK) {
		fprintf(stderr, "descriptor does not parse\n");
		abort();
	}

	HIDReport* report = parser.ReportAt(HID_REPORT_TYPE_INPUT, 0);
	CHECK_TRUE(report != NULL);
	CHECK_TRUE(report->CountItems() > 0);
}


int
main()
{
	RUN_TEST(qemu_usb_tablet_collects_five_buttons);
	RUN_TEST(pen_collects_tip_barrel_and_eraser);
	RUN_TEST(twenty_buttons_do_not_overflow_the_array);
	RUN_TEST(eight_tip_switches_do_not_overflow_the_array);
	RUN_TEST(button_usage_zero_is_ignored);
	RUN_TEST(parser_releases_report_items);

	printf("%d passed, %d failed\n", sPassedTests, sFailedTests);
	return sFailedTests == 0 ? 0 : 1;
}
