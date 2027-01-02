/*
 * Copyright 2027, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef KEYBOARD_REPORT_DECODER_H
#define KEYBOARD_REPORT_DECODER_H


#include <SupportDefs.h>


class HIDReport;
class HIDReportItem;


#define MAX_MODIFIERS	16
#define MAX_KEYS		128


/*!	Turns one HID keyboard input report into modifier bits and key usages.

	The decoder only reads what the HID parser has stored. It does not wait for
	reports and does not touch the hardware, which keeps it testable outside of
	the kernel.
*/
class KeyboardReportDecoder {
public:
								KeyboardReportDecoder(HIDReport &inputReport);

	static	bool				IsModifier(HIDReportItem &item);
	static	bool				IsKeyItem(HIDReportItem &item);
	static	bool				ReportHasKeys(HIDReport &report);
	static	uint32				ResolveUsage(HIDReport &report,
									HIDReportItem &item);
	static	uint32				HaikuKeyCode(uint32 usage);
	static	uint16				UsageID(uint32 usage);
	static	uint16				UsagePage(uint32 usage);

			bool				HasKeyboardUsage() const
									{ return fHasKeyboardUsage; }
			uint32				ModifierCount() const { return fModifierCount; }
			uint32				KeyCount() const { return fKeyCount; }
			HIDReportItem *		KeyItem(uint32 index) const;

			void				DecodeReport();
			uint8				Modifiers() const { return fModifiers; }
			uint32				KeyUsage(uint32 index) const;
			bool				PhantomState() const;

private:
			HIDReport &			fInputReport;
			HIDReportItem *		fModifierItems[MAX_MODIFIERS];
			HIDReportItem *		fKeyItems[MAX_KEYS];
			uint32				fKeyUsages[MAX_KEYS];
			uint32				fModifierCount;
			uint32				fKeyCount;
			uint8				fModifiers;
			bool				fHasKeyboardUsage;
};


#endif // KEYBOARD_REPORT_DECODER_H
