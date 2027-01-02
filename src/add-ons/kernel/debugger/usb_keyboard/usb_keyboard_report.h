/*
 * Copyright 2009-2011, Haiku, Inc. All rights reserved.
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _USB_KEYBOARD_REPORT_H
#define _USB_KEYBOARD_REPORT_H


#if defined(_KERNEL_MODE) || defined(__HAIKU__)
#	include <SupportDefs.h>
#else
#	include <stddef.h>
#	include <stdint.h>
typedef uint8_t uint8;
typedef uint32_t uint32;
#endif


struct usb_keyboard_layout {
	size_t	reportSize;
	uint8	reportID;
	bool	hasReportID;
	uint8	modifierOffset;
	uint8	keyOffset;
	uint8	keyCount;
};


static inline bool
usb_keyboard_layout_valid(const usb_keyboard_layout& layout,
	size_t maxReportSize)
{
	if (layout.reportSize == 0 || layout.reportSize > maxReportSize)
		return false;

	size_t minPayloadOffset = layout.hasReportID ? 1 : 0;
	if (layout.modifierOffset < minPayloadOffset
		|| layout.modifierOffset >= layout.reportSize) {
		return false;
	}

	if (layout.keyCount == 0
		|| layout.keyOffset < minPayloadOffset
		|| layout.keyOffset >= layout.reportSize
		|| layout.keyCount > layout.reportSize - layout.keyOffset) {
		return false;
	}

	if (layout.modifierOffset >= layout.keyOffset
		&& layout.modifierOffset - layout.keyOffset < layout.keyCount) {
		return false;
	}

	return true;
}


static inline size_t
usb_keyboard_decode_report(const usb_keyboard_layout& layout,
	const uint8* current, size_t currentLength, uint8* last, int* outChars,
	size_t outCapacity, const char* unshiftedKeymap, const char* shiftedKeymap,
	const char* altedKeymap)
{
	static const uint32 kModifierControl = 0x01;
	static const uint32 kModifierShift = 0x02;
	static const uint32 kModifierAlt = 0x04;

	static const uint32 kModifierTable[8] = {
		kModifierControl,
		kModifierShift,
		kModifierAlt,
		0,
		kModifierControl,
		kModifierShift,
		kModifierAlt,
		0
	};

	static const uint8 kKeyTable[] = {
		0,	// ERROR
		0,	// ERROR
		0,	// ERROR
		0,	// ERROR
		30,	// A
		48,	// B
		46,	// C
		32,	// D
		18,	// E
		33,	// F
		34,	// G
		35,	// H
		23,	// I
		36,	// J
		37,	// K
		38,	// L
		50,	// M
		49,	// N
		24,	// O
		25,	// P
		16,	// Q
		19,	// R
		31,	// S
		20,	// T
		22,	// U
		47,	// V
		17,	// W
		45,	// X
		21,	// Y
		44,	// Z
		2,	// 1
		3,	// 2
		4,	// 3
		5,	// 4
		6,	// 5
		7,	// 6
		8,	// 7
		9,	// 8
		10,	// 9
		11,	// 0
		28,	// enter
		1,	// Esc
		14,	// Backspace
		15,	// Tab
		57,	// Space
		12,	// -
		13,	// =
		26,	// [
		27,	// ]
		43,	// backslash
		80,	// backslash
		39,	// ;
		40,	// '
		41,	// `
		51,	// ,
		52,	// .
		53,	// /
		0,	// Caps
		0,	// F1
		0,	// F2
		0,	// F3
		0,	// F4
		0,	// F5
		0,	// F6
		0,	// F7
		0,	// F8
		0,	// F9
		0,	// F10
		0,	// F11
		0,	// F12
		0,	// PrintScreen
		0,	// Scroll Lock
		0,	// Pause (0x7f with Ctrl)
		0,	// Insert
		0x80 | 'H',	// Home
		0x80 | '5',	// Page up
		0x80 | '3',	// Delete
		0x80 | 'F',	// End
		0x80 | '6',	// Page down
		0x80 | 'C',	// Right arrow
		0x80 | 'D',	// Left arrow
		0x80 | 'B',	// Down arrow
		0x80 | 'A',	// Up arrow
		0,	// Num Lock
		53,	// Pad /
		55,	// Pad *
		12,	// Pad -
		54,	// Pad +
		28,	// Pad Enter
		2,	// Pad 1
		3,	// Pad 2
		4,	// Pad 3
		5,	// Pad 4
		6,	// Pad 5
		7,	// Pad 6
		8,	// Pad 7
		9,	// Pad 8
		10,	// Pad 9
		11,	// Pad 0
		52,	// Pad .
		86,	// <
		0,	// Menu
		0,	// Power
		13	// Pad =
	};

	const size_t kKeyTableSize = sizeof(kKeyTable) / sizeof(kKeyTable[0]);

	if (current == NULL || last == NULL || outChars == NULL
		|| unshiftedKeymap == NULL || shiftedKeymap == NULL
		|| altedKeymap == NULL) {
		return 0;
	}
	if (!usb_keyboard_layout_valid(layout, layout.reportSize))
		return 0;

	const size_t keyStart = layout.keyOffset;
	const size_t keyEnd = keyStart + layout.keyCount;
	const size_t modEnd = (size_t)layout.modifierOffset + 1;
	const size_t minRequired = keyEnd > modEnd ? keyEnd : modEnd;

	if (currentLength < minRequired)
		return 0;

	if (layout.hasReportID && current[0] != layout.reportID)
		return 0;

	bool phantomState = true;
	for (size_t i = keyStart; i < keyEnd; i++) {
		if (current[i] != 0x01) {
			phantomState = false;
			break;
		}
	}

	if (phantomState)
		return 0;

	uint8 modifiers = 0;
	for (uint32 i = 0; i < 8; i++) {
		if ((current[layout.modifierOffset] & (1U << i)) != 0)
			modifiers |= kModifierTable[i];
	}

	size_t written = 0;
	for (size_t i = keyStart; i < keyEnd; i++) {
		if (current[i] == 0x00 || current[i] == 0x01)
			continue;

		bool found = false;
		for (size_t j = keyStart; j < keyEnd; j++) {
			if (last[j] == current[i]) {
				found = true;
				break;
			}
		}

		if (found)
			continue;

		if (current[i] >= kKeyTableSize)
			continue;

		uint8 key = kKeyTable[current[i]];
		if (key == 0)
			continue;

		int result = -1;
		if ((key & 0x80) != 0) {
			uint8 code = key & ~0x80;
			size_t needed = (code == '5' || code == '6' || code == '3') ? 4 : 3;
			if (needed > outCapacity - written)
				continue;

			outChars[written++] = 27;
			outChars[written++] = '[';
			outChars[written++] = code;
			if (needed == 4)
				outChars[written++] = '~';
			continue;
		} else if ((modifiers & kModifierControl) != 0) {
			char c = shiftedKeymap[key];
			if (c >= 'A' && c <= 'Z')
				result = 0x1f & c;
		} else if ((modifiers & kModifierAlt) != 0)
			result = (unsigned char)altedKeymap[key];
		else if ((modifiers & kModifierShift) != 0)
			result = (unsigned char)shiftedKeymap[key];
		else
			result = (unsigned char)unshiftedKeymap[key];

		if (result <= 0)
			continue;

		if (written < outCapacity)
			outChars[written++] = result;
	}

	size_t copyLength = currentLength < layout.reportSize
		? currentLength : layout.reportSize;
	for (size_t i = 0; i < copyLength; i++)
		last[i] = current[i];
	for (size_t i = copyLength; i < layout.reportSize; i++)
		last[i] = 0;

	return written;
}


#endif	// _USB_KEYBOARD_REPORT_H
