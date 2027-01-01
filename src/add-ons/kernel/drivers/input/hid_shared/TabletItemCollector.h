/*
 * Copyright 2027, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef TABLET_ITEM_COLLECTOR_H
#define TABLET_ITEM_COLLECTOR_H


#include <InterfaceDefs.h>

#include "HIDReport.h"
#include "HIDReportItem.h"


#ifndef B_MAX_MOUSE_BUTTONS
#	define B_MAX_MOUSE_BUTTONS		8
#endif

#ifndef B_MAX_DIGITIZER_SWITCHES
#	define B_MAX_DIGITIZER_SWITCHES	5
#endif


struct tablet_item_lists {
	HIDReportItem*	buttons[B_MAX_MOUSE_BUTTONS];
	HIDReportItem*	switches[B_MAX_DIGITIZER_SWITCHES];
	uint32			buttonCount;
	uint32			switchCount;
};


void collect_tablet_items(HIDReport& report, tablet_item_lists& lists);


#endif // TABLET_ITEM_COLLECTOR_H
