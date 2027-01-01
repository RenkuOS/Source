/*
 * Copyright 2013 Stephan Aßmus <superstippi@gmx.de>
 * Copyright 2010-2011 Enrique Medina Gremaldos <quiqueiii@gmail.com>
 * Copyright 2008-2011 Michael Lotz <mmlr@mlotz.ch>
 * Copyright 2027, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "TabletItemCollector.h"

#include <string.h>
#include <usb/USB_hid.h>
#include <usb/USB_hid_page_digitizers.h>


void
collect_tablet_items(HIDReport& report, tablet_item_lists& lists)
{
	memset(&lists, 0, sizeof(lists));

	for (uint32 i = 0; i < report.CountItems(); i++) {
		HIDReportItem* item = report.ItemAt(i);
		if (item == NULL || !item->HasData())
			continue;

		// Usage 0 is not a button, and there is no room past the arrays.
		// Extra tip switches from a multi-touch descriptor used to write
		// past fSwitches.
		if (lists.buttonCount < B_MAX_MOUSE_BUTTONS
			&& item->UsagePage() == B_HID_USAGE_PAGE_BUTTON
			&& item->UsageID() >= 1
			&& item->UsageID() <= B_MAX_MOUSE_BUTTONS) {
			lists.buttons[lists.buttonCount++] = item;
		}

		if (lists.switchCount < B_MAX_DIGITIZER_SWITCHES
			&& item->UsagePage() == B_HID_USAGE_PAGE_DIGITIZER
			&& item->UsageID() >= B_HID_UID_DIG_TIP_SWITCH
			&& item->UsageID() <= B_HID_UID_DIG_TABLET_PICK) {
			lists.switches[lists.switchCount++] = item;
		}
	}
}
