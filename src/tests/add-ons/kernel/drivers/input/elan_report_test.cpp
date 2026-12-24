/*
 * SPDX-License-Identifier: MIT
 * RenkuOS ELAN, elan_report_test.cpp
 * Test report lengths, sparse contacts and failure atomicity without I2C.
 */

#include "ELANReport.h"

#include <stdio.h>
#include <string.h>


#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "failed at line %d, %s\n", __LINE__, #condition); \
		return 1; \
	} \
} while (0)


static int
check_buttons(bool precise)
{
	uint8_t data[ELAN_MAX_REPORT_LENGTH] = {};
	data[0] = precise ? 39 : 34;
	data[2] = precise ? 0x60 : 0x5d;
	data[3] = 0x19; // two fingers and the left button
	data[5] = 10;
	data[10] = 100;
	elan_report report = {};
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.count == 2 && report.buttons == 1);

	// An edge contact must not freeze the good finger.
	data[5] = 20;
	data[10] = 101;
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.buttons == 1 && report.count == 1 && report.mask == 1);
	CHECK(report.fingers[0].x == 20 && report.cancelTap);

	// Deliver the release even if this is the last frame. A new press
	// must be classified using the one valid finger, not the old pair.
	for (uint8_t buttons = 0; buttons < 8; buttons++) {
		data[3] = 0x18 | buttons;
		CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
			== ELAN_TOUCH_REPORT);
		CHECK(report.buttons == buttons && report.count == 1);
		CHECK(report.cancelTap == (buttons == 0));
		CHECK(report.mask == 1 && report.fingers[0].x == 20);
	}

	// A bad first slot must not hide the second packed record.
	data[3] = 0x18;
	data[10] = 100;
	data[precise ? 7 : 6] = 101;
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.buttons == 0 && report.mask == 2 && report.count == 1);
	CHECK(report.fingers[1].x == 100);
	CHECK(report.cancelTap);

	// An edge press can have no usable position until the button comes
	// back up. Those two fingers still belong to the same click.
	data[3] = 0x09;
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.buttons == 1 && report.count == 0 && !report.cancelTap);
	data[precise ? 7 : 6] = 50;
	data[3] = 0x18;
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.cancelTap && report.count == 2);
	CHECK(decode_elan_report(data, data[0], 100, 100, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(!report.cancelTap && report.count == 2);

	data[3] = 0;
	CHECK(decode_elan_report(data, data[0] - 1, 100, 100, 0, report)
		== ELAN_BAD_REPORT);
	CHECK(report.buttons == 0 && report.mask == 3);
	data[0] = data[1] = 0xff;
	CHECK(decode_elan_report(data, sizeof(data), 100, 100, 0, report)
		== ELAN_IGNORE_REPORT);
	CHECK(report.buttons == 0 && report.mask == 3);
	return 0;
}


int
main()
{
	CHECK(check_buttons(false) == 0);
	CHECK(check_buttons(true) == 0);

	elan_report report = {};
	uint8_t data[ELAN_MAX_REPORT_LENGTH] = {};
	CHECK(decode_elan_report(NULL, 0, 4095, 4095, 0, report)
		== ELAN_BAD_REPORT);

	for (unsigned id = 0; id <= 255; id++) {
		data[2] = (uint8_t)id;
		for (size_t length = 0; length <= sizeof(data) + 1; length++) {
			data[0] = (uint8_t)length;
			for (size_t capacity = 0; capacity <= sizeof(data); capacity++) {
				bool valid = (id == 0x5d || id == 0x60) && length >= 4
					&& length <= capacity;
				elan_report_status expected = ELAN_BAD_REPORT;
				if (capacity >= 3 && (length == 0 || id == 0x5e || id == 0x5f))
					expected = ELAN_IGNORE_REPORT;
				CHECK(decode_elan_report(data, capacity, 4095, 4095, 0, report)
					== (valid ? ELAN_TOUCH_REPORT : expected));
			}
		}
	}

	// Slots 1 and 4, two packed records but logically indexed widths.
	data[0] = 39;
	data[2] = 0x60;
	data[3] = 0x91;
	data[4] = 1;
	data[7] = 50;
	data[8] = 255;
	data[10] = 5;
	data[34] = 0x47;
	data[37] = 0x93;
	CHECK(decode_elan_report(data, 39, 300, 100, 25, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.mask == 18 && report.count == 2 && report.buttons == 1);
	CHECK(report.fingers[1].x == 256 && report.fingers[1].y == 50);
	CHECK(report.fingers[1].pressure == 280 && report.fingers[1].width == 7);
	CHECK(report.fingers[4].x == 5 && report.fingers[4].width == 9);

	// Slot 4 needs its width at byte 37, even with only two records.
	data[0] = 37;
	CHECK(decode_elan_report(data, 39, 300, 100, 25, report)
		== ELAN_BAD_REPORT);
	CHECK(report.mask == 18 && report.buttons == 1);
	data[0] = 38;
	data[30] = 0x40;
	CHECK(decode_elan_report(data, 39, 300, 100, 25, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.count == 2 && report.mask == 18 && report.buttons == 1);
	data[9] = 2;
	CHECK(decode_elan_report(data, 39, 300, 100, 25, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.count == 1 && report.mask == 2 && report.cancelTap);

	memset(data, 0, sizeof(data));
	data[0] = 34;
	data[2] = 0x5d;
	data[3] = 0xf8;
	data[24] = 0xab;
	data[25] = 1;
	data[26] = 2;
	CHECK(decode_elan_report(data, 34, 4095, 4095, 0, report)
		== ELAN_TOUCH_REPORT);
	CHECK(report.count == 5 && report.fingers[4].x == 0xa01
		&& report.fingers[4].y == 0xb02);
	// Five packed records end at byte 28. Vary the padding.
	data[0] = 28;
	CHECK(decode_elan_report(data, 34, 4095, 4095, 0, report)
		== ELAN_BAD_REPORT);
	CHECK(report.count == 5 && report.fingers[4].x == 0xa01);
	data[0] = 29;
	CHECK(decode_elan_report(data, 34, 4095, 4095, 0, report)
		== ELAN_TOUCH_REPORT);
	data[1] = 1;
	CHECK(decode_elan_report(data, 34, 4095, 4095, 0, report)
		== ELAN_BAD_REPORT);
	return 0;
}

/* end of elan_report_test.cpp */
