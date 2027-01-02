/*
 * Copyright 2027, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "KeyboardReportDecoder.h"

#include "HIDReport.h"
#include "HIDReportItem.h"

#include <interface/InterfaceDefs.h>
#include <keyboard_mouse_driver.h>
#include <string.h>
#include <usb/USB_hid.h>
#include <usb/USB_hid_page_keyboard.h>


static const uint32 kKeyTable[] = {
	0x00,	// ERROR
	0x00,	// ERROR
	0x00,	// ERROR
	0x00,	// ERROR
	0x3c,	// A
	0x50,	// B
	0x4e,	// C
	0x3e,	// D
	0x29,	// E
	0x3f,	// F
	0x40,	// G
	0x41,	// H
	0x2e,	// I
	0x42,	// J
	0x43,	// K
	0x44,	// L
	0x52,	// M
	0x51,	// N
	0x2f,	// O
	0x30,	// P
	0x27,	// Q
	0x2a,	// R
	0x3d,	// S
	0x2b,	// T
	0x2d,	// U
	0x4f,	// V
	0x28,	// W
	0x4d,	// X
	0x2c,	// Y
	0x4c,	// Z
	0x12,	// 1
	0x13,	// 2
	0x14,	// 3
	0x15,	// 4
	0x16,	// 5
	0x17,	// 6
	0x18,	// 7
	0x19,	// 8
	0x1a,	// 9
	0x1b,	// 0
	0x47,	// enter
	0x01,	// Esc
	0x1e,	// Backspace
	0x26,	// Tab
	0x5e,	// Space
	0x1c,	// -
	0x1d,	// =
	0x31,	// [
	0x32,	// ]
	0x33,	// backslash
	0x33,	// backslash
	0x45,	// ;
	0x46,	// '
	0x11,	// `
	0x53,	// ,
	0x54,	// .
	0x55,	// /
	B_CAPS_LOCK_KEY,	// Caps
	0x02,	// F1
	0x03,	// F2
	0x04,	// F3
	0x05,	// F4
	0x06,	// F5
	0x07,	// F6
	0x08,	// F7
	0x09,	// F8
	0x0a,	// F9
	0x0b,	// F10
	0x0c,	// F11
	0x0d,	// F12
	0x0e,	// PrintScreen
	B_SCROLL_KEY,	// Scroll Lock
	B_PAUSE_KEY,	// Pause (0x7f with Ctrl)
	0x1f,	// Insert
	0x20,	// Home
	0x21,	// Page up
	0x34,	// Delete
	0x35,	// End
	0x36,	// Page down
	0x63,	// Right arrow
	0x61,	// Left arrow
	0x62,	// Down arrow
	0x57,	// Up arrow
	0x22,	// Num Lock
	0x23,	// Pad /
	0x24,	// Pad *
	0x25,	// Pad -
	0x3a,	// Pad +
	0x5b,	// Pad Enter
	0x58,	// Pad 1
	0x59,	// Pad 2
	0x5a,	// Pad 3
	0x48,	// Pad 4
	0x49,	// Pad 5
	0x4a,	// Pad 6
	0x37,	// Pad 7
	0x38,	// Pad 8
	0x39,	// Pad 9
	0x64,	// Pad 0
	0x65,	// Pad .
	0x69,	// <
	KEY_Menu,	// Menu
	0x00,	// Power unmapped
	B_NUMPAD_EQUAL_KEY,	// Pad =
	0x00,	// F13 unmapped
	0x00,	// F14 unmapped
	0x00,	// F15 unmapped
	0x00,	// F16 unmapped
	0x00,	// F17 unmapped
	0x00,	// F18 unmapped
	0x00,	// F19 unmapped
	0x00,	// F20 unmapped
	0x00,	// F21 unmapped
	0x00,	// F22 unmapped
	0x00,	// F23 unmapped
	0x00,	// F24 unmapped
	0x00,	// Execute unmapped
	0x00,	// Help unmapped
	0x00,	// Menu unmapped
	0x00,	// Select unmapped
	0x00,	// Stop unmapped
	0x00,	// Again unmapped
	0x00,	// Undo unmapped
	0x00,	// Cut unmapped
	0x00,	// Copy unmapped
	0x00,	// Paste unmapped
	0x00,	// Find unmapped
	0x00,	// Mute unmapped
	0x00,	// Volume up unmapped
	0x00,	// Volume down unmapped
	0x00,	// CapsLock unmapped
	0x00,	// NumLock unmapped
	0x00,	// Scroll lock unmapped
	0x70,	// Keypad . on Brazilian ABNT2
	0x00,	// = sign
	0x6b,	// Ro (\\ key, japanese)
	0x6e,	// Katakana/Hiragana, second key right to spacebar, japanese
	0x6a,	// Yen (macron key, japanese)
	0x6d,	// Henkan, first key right to spacebar, japanese
	0x6c,	// Muhenkan, key left to spacebar, japanese
	0x00,	// Keyboard International6 unmapped
	0x00,	// Keyboard International7 unmapped
	0x00,	// Keyboard International8 unmapped
	0x00,	// Keyboard International9 unmapped
	0xf0,	// Hangul, korean, Kana, Mac japanese USB
	0xf1,	// Hangul_Hanja, korean, Eisu, Mac japanese USB
};


/*static*/ uint16
KeyboardReportDecoder::UsagePage(uint32 usage)
{
	return (uint16)(usage >> 16);
}


/*static*/ uint16
KeyboardReportDecoder::UsageID(uint32 usage)
{
	return (uint16)(usage & 0xffff);
}


/*static*/ bool
KeyboardReportDecoder::IsModifier(HIDReportItem &item)
{
	return item.UsagePage() == B_HID_USAGE_PAGE_KEYBOARD
		&& item.UsageID() >= B_HID_UID_KB_LEFT_CONTROL
		&& item.UsageID() <= B_HID_UID_KB_RIGHT_GUI;
}


/*static*/ bool
KeyboardReportDecoder::IsKeyItem(HIDReportItem &item)
{
	if (!item.HasData())
		return false;

	if (item.UsagePage() == B_HID_USAGE_PAGE_KEYBOARD)
		return !IsModifier(item);

	if (item.UsagePage() == B_HID_USAGE_PAGE_CONSUMER)
		return true;

	return item.UsagePage() == B_HID_USAGE_PAGE_BUTTON && item.Array();
}


/*static*/ bool
KeyboardReportDecoder::ReportHasKeys(HIDReport &report)
{
	for (uint32 i = 0; i < report.CountItems(); i++) {
		HIDReportItem *item = report.ItemAt(i);
		if (item != NULL && IsKeyItem(*item))
			return true;
		if (item != NULL && item->HasData() && IsModifier(*item))
			return true;
	}

	return false;
}


/*static*/ uint32
KeyboardReportDecoder::ResolveUsage(HIDReport &report, HIDReportItem &item)
{
	if (item.Extract() != B_OK || !item.Valid())
		return 0;

	if (!item.Array()) {
		if (item.Data() == 0)
			return 0;
		return item.Usage();
	}

	uint32 index = item.Data() - item.Minimum();
	if (item.Minimum() == 0 && item.UsageCount() > 0
		&& item.UsageCount() == item.Maximum() - item.Minimum()) {
		// The usage list is one shorter than the logical range: 0 means
		// "no key", and the first listed usage is selected by the value 1.
		if (item.Data() == 0)
			return 0;
		index = item.Data() - 1;
	}

	uint32 offset = item.UsageOffset() + index;
	if (report.Usages() == NULL || offset >= report.CountUsages()
		|| index >= item.UsageCount())
		return 0;

	uint32 usage = report.Usages()[offset];
	if (UsageID(usage) == 0)
		return 0;

	return usage;
}


/*static*/ uint32
KeyboardReportDecoder::HaikuKeyCode(uint32 usage)
{
	if (usage == 0)
		return 0;

	if (UsagePage(usage) == B_HID_USAGE_PAGE_KEYBOARD) {
		uint16 id = UsageID(usage);
		if (id < B_COUNT_OF(kKeyTable) && kKeyTable[id] != 0)
			return kKeyTable[id];
	}

	return usage;
}


KeyboardReportDecoder::KeyboardReportDecoder(HIDReport &inputReport)
	:
	fInputReport(inputReport),
	fModifierCount(0),
	fKeyCount(0),
	fModifiers(0),
	fHasKeyboardUsage(false)
{
	memset(fModifierItems, 0, sizeof(fModifierItems));
	memset(fKeyItems, 0, sizeof(fKeyItems));
	memset(fKeyUsages, 0, sizeof(fKeyUsages));

	for (uint32 i = 0; i < inputReport.CountItems(); i++) {
		HIDReportItem *item = inputReport.ItemAt(i);
		if (item == NULL || !item->HasData())
			continue;

		if (item->UsagePage() != B_HID_USAGE_PAGE_KEYBOARD
			&& item->UsagePage() != B_HID_USAGE_PAGE_CONSUMER
			&& item->UsagePage() != B_HID_USAGE_PAGE_BUTTON) {
			continue;
		}

		fHasKeyboardUsage = true;

		if (IsModifier(*item)) {
			if (fModifierCount < MAX_MODIFIERS)
				fModifierItems[fModifierCount++] = item;
		} else if (IsKeyItem(*item) && fKeyCount < MAX_KEYS)
			fKeyItems[fKeyCount++] = item;
	}
}


HIDReportItem *
KeyboardReportDecoder::KeyItem(uint32 index) const
{
	if (index >= fKeyCount)
		return NULL;
	return fKeyItems[index];
}


void
KeyboardReportDecoder::DecodeReport()
{
	fModifiers = 0;
	for (uint32 i = 0; i < fModifierCount; i++) {
		HIDReportItem *modifier = fModifierItems[i];
		if (modifier == NULL)
			break;

		if (modifier->Extract() == B_OK && modifier->Valid()) {
			fModifiers |= (modifier->Data() & 1)
				<< (modifier->UsageID() - B_HID_UID_KB_LEFT_CONTROL);
		}
	}

	for (uint32 i = 0; i < fKeyCount; i++) {
		HIDReportItem *key = fKeyItems[i];
		if (key == NULL) {
			fKeyUsages[i] = 0;
			continue;
		}

		fKeyUsages[i] = ResolveUsage(fInputReport, *key);
	}
}


uint32
KeyboardReportDecoder::KeyUsage(uint32 index) const
{
	if (index >= fKeyCount)
		return 0;
	return fKeyUsages[index];
}


bool
KeyboardReportDecoder::PhantomState() const
{
	if (fKeyCount == 0)
		return false;

	for (uint32 i = 0; i < fKeyCount; i++) {
		HIDReportItem *item = fKeyItems[i];
		if (item == NULL
			|| item->UsagePage() != B_HID_USAGE_PAGE_KEYBOARD
			|| UsageID(fKeyUsages[i]) != 1) {
			return false;
		}
	}

	return true;
}
