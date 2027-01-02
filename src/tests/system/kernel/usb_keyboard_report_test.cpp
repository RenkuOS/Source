/*
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../../add-ons/kernel/debugger/usb_keyboard/usb_keyboard_report.h"


static char sUnshiftedMap[128];
static char sShiftedMap[128];
static char sAltedMap[128];


static void
init_test_keymaps()
{
	memset(sUnshiftedMap, 0, sizeof(sUnshiftedMap));
	memset(sShiftedMap, 0, sizeof(sShiftedMap));
	memset(sAltedMap, 0, sizeof(sAltedMap));

	// Minimal US keymap entries matching debugger_keymaps.h scancodes
	sUnshiftedMap[30] = 'a';
	sShiftedMap[30] = 'A';
	sUnshiftedMap[32] = 'd';
	sShiftedMap[32] = 'D';
	sUnshiftedMap[28] = '\n';
	sShiftedMap[28] = '\n';
	sUnshiftedMap[14] = '\b';
	sShiftedMap[14] = '\b';
	sUnshiftedMap[57] = ' ';
	sShiftedMap[57] = ' ';
	sUnshiftedMap[2] = '1';
	sShiftedMap[2] = '!';
	sAltedMap[30] = 'a';
}


static void
test_layout_validation()
{
	usb_keyboard_layout boot = { 8, 0, false, 0, 2, 6 };
	assert(usb_keyboard_layout_valid(boot, 64));

	usb_keyboard_layout apple = { 10, 1, true, 1, 3, 6 };
	assert(usb_keyboard_layout_valid(apple, 64));

	// Reject invalid sizes, bounds, and overlapping offsets
	usb_keyboard_layout zeroSize = { 0, 0, false, 0, 2, 6 };
	assert(!usb_keyboard_layout_valid(zeroSize, 64));

	usb_keyboard_layout tooBig = { 65, 0, false, 0, 2, 6 };
	assert(!usb_keyboard_layout_valid(tooBig, 64));

	usb_keyboard_layout zeroKeys = { 8, 0, false, 0, 2, 0 };
	assert(!usb_keyboard_layout_valid(zeroKeys, 64));

	usb_keyboard_layout modOob = { 8, 0, false, 8, 2, 6 };
	assert(!usb_keyboard_layout_valid(modOob, 64));

	usb_keyboard_layout keyOob = { 8, 0, false, 0, 3, 6 };
	assert(!usb_keyboard_layout_valid(keyOob, 64));

	usb_keyboard_layout modOverlapsKeys = { 8, 0, false, 2, 2, 6 };
	assert(!usb_keyboard_layout_valid(modOverlapsKeys, 64));

	// Report ID occupies byte 0, so modifiers/keys cannot start at 0
	usb_keyboard_layout modAtReportId = { 10, 1, true, 0, 3, 6 };
	assert(!usb_keyboard_layout_valid(modAtReportId, 64));

	usb_keyboard_layout keyAtReportId = { 10, 1, true, 1, 0, 6 };
	assert(!usb_keyboard_layout_valid(keyAtReportId, 64));
}


static void
test_decode_boot_protocol_short_and_unmapped()
{
	usb_keyboard_layout boot = { 8, 0, false, 0, 2, 6 };
	uint8 last[64];
	memset(last, 0, sizeof(last));
	int chars[16];

	// Press 'a' (HID 0x04)
	uint8 pressA[8] = { 0x00, 0x00, 0x04, 0, 0, 0, 0, 0 };
	size_t n = usb_keyboard_decode_report(boot, pressA, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 1 && chars[0] == 'a');

	// Short / truncated packet (< 8 bytes) is ignored without clobbering last
	uint8 shortPkt[8] = { 0x00, 0x00, 0x07, 0, 0, 0, 0, 0 };
	n = usb_keyboard_decode_report(boot, shortPkt, 2, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);
	assert(last[2] == 0x04);

	// Zero-length packet ignored
	n = usb_keyboard_decode_report(boot, shortPkt, 0, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);

	// Holding 'a' emits nothing new
	n = usb_keyboard_decode_report(boot, pressA, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);

	// Phantom rollover state (0x01 in all 6 slots) ignored and preserves last
	uint8 phantom[8] = { 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 };
	n = usb_keyboard_decode_report(boot, phantom, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);
	assert(last[2] == 0x04);

	// Release all
	uint8 release[8] = { 0 };
	n = usb_keyboard_decode_report(boot, release, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);

	// Unmapped keys (Caps Lock 0x39, F1 0x3a) must NOT emit NUL (0) bytes
	uint8 unmapped[8] = { 0x00, 0x00, 0x39, 0x3a, 0, 0, 0, 0 };
	n = usb_keyboard_decode_report(boot, unmapped, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);

	// Delete key (HID 0x4c -> ESC [ 3 ~)
	uint8 pressDel[8] = { 0x00, 0x00, 0x4c, 0, 0, 0, 0, 0 };
	n = usb_keyboard_decode_report(boot, pressDel, 8, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 4 && chars[0] == 27 && chars[1] == '[' && chars[2] == '3'
		&& chars[3] == '~');
}


static void
test_decode_apple_internal_keyboard_report_id()
{
	// Exact MacBookPro11,3 (05ac:0263) layout:
	// [0]=ReportID(0x01), [1]=modifiers, [2]=reserved, [3..8]=6 keys, [9]=Eject/Fn
	usb_keyboard_layout apple = { 10, 1, true, 1, 3, 6 };
	uint8 last[64];
	memset(last, 0, sizeof(last));
	int chars[16];

	// Press 'a' with Report ID 0x01: MUST decode as 'a', NOT Ctrl-A!
	uint8 pressA[10] = { 0x01, 0x00, 0x00, 0x04, 0, 0, 0, 0, 0, 0x00 };
	size_t n = usb_keyboard_decode_report(apple, pressA, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 1 && chars[0] == 'a');

	// Short packet (only 2 bytes for Report ID 0x52 Consumer Control) ignored
	uint8 mediaKey[10] = { 0x52, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0x00 };
	n = usb_keyboard_decode_report(apple, mediaKey, 2, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);
	assert(last[3] == 0x04);

	// Full-length unrelated Report ID 0x52 also ignored without touching last
	n = usb_keyboard_decode_report(apple, mediaKey, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);
	assert(last[3] == 0x04);

	// Release all
	uint8 release[10] = { 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x00 };
	n = usb_keyboard_decode_report(apple, release, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 0);

	// Shift+'a' with Apple Fn byte (0x02) set in byte 9:
	// MUST decode as 'A' and ignore byte 9.
	uint8 shiftAWithFn[10] = { 0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0, 0x02 };
	n = usb_keyboard_decode_report(apple, shiftAWithFn, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 1 && chars[0] == 'A');

	// Release, then Ctrl+'d' (modifiers=0x01 at byte 1, HID 0x07 at byte 3)
	usb_keyboard_decode_report(apple, release, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	uint8 ctrlD[10] = { 0x01, 0x01, 0x00, 0x07, 0, 0, 0, 0, 0, 0x00 };
	n = usb_keyboard_decode_report(apple, ctrlD, 10, last, chars, 16,
		sUnshiftedMap, sShiftedMap, sAltedMap);
	assert(n == 1 && chars[0] == (0x1f & 'D'));
}


int
main()
{
	init_test_keymaps();
	test_layout_validation();
	test_decode_boot_protocol_short_and_unmapped();
	test_decode_apple_internal_keyboard_report_id();
	printf("usb_keyboard_report_test: ALL PASSED\n");
	return 0;
}
