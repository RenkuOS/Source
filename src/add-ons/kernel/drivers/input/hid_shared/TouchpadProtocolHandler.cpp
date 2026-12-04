/*
 * Copyright 2026, atomozero <bernardi.andrea@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Driver.h"
#include "TouchpadProtocolHandler.h"

#include "HIDCollection.h"
#include "HIDDevice.h"
#include "HIDParser.h"
#include "HIDReport.h"
#include "HIDReportItem.h"

#include <new>
#include <string.h>
#include <usb/USB_hid.h>

#include <kernel.h>


static const uint8 kButtonLeft = 0x01;
static const uint8 kButtonRight = 0x02;
static const uint8 kButtonMiddle = 0x04;

// A Precision Touchpad reports no pressure: a contact is given one that
// movement_maker takes for a finger (see the specs below).
static const uint8 kContactPressure = 50;


TouchpadProtocolHandler::TouchpadProtocolHandler(HIDReport& report)
	:
	ProtocolHandler(report.Device(), "input/touchpad/" DEVICE_PATH_SUFFIX "/",
		0),
	fReport(report),
	fContactSlots(0),
	fContactCount(NULL),
	fButton(NULL),
	fFrameFingers(0),
	fFrameExpected(0),
	fFrameReceived(0),
	fFramePressed(false),
	fFingerCount(0),
	fActiveID(-1),
	fClickButton(0),
	fHasPendingEvent(false)
{
	memset(fContacts, 0, sizeof(fContacts));
	memset(fFrame, 0, sizeof(fFrame));
	memset(fFingers, 0, sizeof(fFingers));
	_CollectContacts();

	fContactCount = report.FindItem(B_HID_USAGE_PAGE_DIGITIZER,
		B_HID_UID_DIG_CONTACT_COUNT);
	fButton = report.FindItem(B_HID_USAGE_PAGE_BUTTON, 1);

	fMinX = fContacts[0].x->Minimum();
	fMaxX = fContacts[0].x->Maximum();
	fMinY = fContacts[0].y->Minimum();
	fMaxY = fContacts[0].y->Maximum();

	// Positions are reported in the units of the pad, from 0, with y growing
	// upwards as on the Synaptics pads movement_maker was written for.
	memset(&fSpecs, 0, sizeof(fSpecs));
	fSpecs.areaStartX = 0;
	fSpecs.areaEndX = fMaxX - fMinX;
	fSpecs.areaStartY = 0;
	fSpecs.areaEndY = fMaxY - fMinY;
	// The Synaptics PS/2 driver uses 50 for a pad about 4000 units wide.
	fSpecs.edgeMotionWidth = max_c(fSpecs.areaEndX * 50 / 4000, 1);
	fSpecs.minPressure = 0;
	fSpecs.realMaxPressure = 100;
	fSpecs.maxPressure = 255;

	TRACE_ALWAYS("precision touchpad: %d contacts, %" B_PRIu32 " x %" B_PRIu32
		", %s\n", fContactSlots, fMaxX - fMinX, fMaxY - fMinY,
		fButton != NULL ? "clickpad" : "no button");
}


/*!	Groups the items of the report by finger collection. A finger collection
	holds one item of each kind, so the next contact ID, tip switch, X or Y
	starts the next finger.
*/
void
TouchpadProtocolHandler::_CollectContacts()
{
	int slot = 0;
	for (uint32 i = 0; i < fReport.CountItems(); i++) {
		HIDReportItem* item = fReport.ItemAt(i);
		if (item == NULL || !item->HasData())
			continue;

		HIDReportItem** field = NULL;
		uint16 page = item->UsagePage();
		uint16 usage = item->UsageID();
		if (page == B_HID_USAGE_PAGE_DIGITIZER) {
			if (usage == B_HID_UID_DIG_CONTACT_IDENTIFIER)
				field = &fContacts[slot].id;
			else if (usage == B_HID_UID_DIG_TIP_SWITCH)
				field = &fContacts[slot].tip;
			else if (usage == B_HID_UID_DIG_TOUCH_VALID)
				field = &fContacts[slot].confidence;
		} else if (page == B_HID_USAGE_PAGE_GENERIC_DESKTOP) {
			if (usage == B_HID_UID_GD_X)
				field = &fContacts[slot].x;
			else if (usage == B_HID_UID_GD_Y)
				field = &fContacts[slot].y;
		}
		if (field == NULL)
			continue;

		if (*field != NULL) {
			if (slot + 1 >= kMaxContacts)
				break;
			slot++;
			// the same kind of item, in the next slot
			field = (HIDReportItem**)((addr_t)field + sizeof(contact));
		}
		*field = item;
	}

	fContactSlots = 0;
	for (int i = 0; i < kMaxContacts; i++) {
		if (fContacts[i].x == NULL || fContacts[i].y == NULL
			|| fContacts[i].tip == NULL) {
			break;
		}
		fContactSlots++;
	}
}


/*static*/ bool
TouchpadProtocolHandler::IsPrecisionTouchpad(HIDReport& report)
{
	HIDReportItem* x = report.FindItem(B_HID_USAGE_PAGE_GENERIC_DESKTOP,
		B_HID_UID_GD_X);
	HIDReportItem* y = report.FindItem(B_HID_USAGE_PAGE_GENERIC_DESKTOP,
		B_HID_UID_GD_Y);
	return x != NULL && !x->Relative() && y != NULL && !y->Relative()
		&& report.FindItem(B_HID_USAGE_PAGE_DIGITIZER,
			B_HID_UID_DIG_CONTACT_IDENTIFIER) != NULL
		&& report.FindItem(B_HID_USAGE_PAGE_DIGITIZER,
			B_HID_UID_DIG_TIP_SWITCH) != NULL;
}


/*static*/ bool
TouchpadProtocolHandler::HasPrecisionTouchpad(HIDParser& parser)
{
	HIDCollection* root = parser.RootCollection();
	if (root == NULL)
		return false;

	uint32 reportCount = parser.CountReports(HID_REPORT_TYPE_INPUT);
	for (uint32 i = 0; i < root->CountChildrenFlat(COLLECTION_APPLICATION);
			i++) {
		HIDCollection* collection = root->ChildAtFlat(COLLECTION_APPLICATION,
			i);
		if (collection == NULL
			|| collection->UsagePage() != B_HID_USAGE_PAGE_DIGITIZER
			|| collection->UsageID() != B_HID_UID_DIG_TOUCH_PAD
			|| reportCount == 0) {
			continue;
		}

		HIDReport* reports[reportCount];
		uint32 count = 0;
		collection->BuildReportList(HID_REPORT_TYPE_INPUT, reports, count);
		for (uint32 j = 0; j < count; j++) {
			if (IsPrecisionTouchpad(*reports[j]))
				return true;
		}
	}
	return false;
}


void
TouchpadProtocolHandler::AddHandlers(HIDDevice& device,
	HIDCollection& collection, ProtocolHandler*& handlerList)
{
	if (collection.UsagePage() != B_HID_USAGE_PAGE_DIGITIZER
		|| collection.UsageID() != B_HID_UID_DIG_TOUCH_PAD) {
		return;
	}

	HIDParser& parser = device.Parser();
	uint32 maxReportCount = parser.CountReports(HID_REPORT_TYPE_INPUT);
	if (maxReportCount == 0)
		return;

	uint32 inputReportCount = 0;
	HIDReport* inputReports[maxReportCount];
	collection.BuildReportList(HID_REPORT_TYPE_INPUT, inputReports,
		inputReportCount);

	for (uint32 i = 0; i < inputReportCount; i++) {
		if (!IsPrecisionTouchpad(*inputReports[i]))
			continue;

		ProtocolHandler* handler = new(std::nothrow) TouchpadProtocolHandler(
			*inputReports[i]);
		if (handler == NULL)
			continue;

		handler->SetNextHandler(handlerList);
		handlerList = handler;
	}
}


status_t
TouchpadProtocolHandler::Control(uint32* cookie, uint32 op, void* buffer,
	size_t length)
{
	switch (op) {
		case B_GET_DEVICE_NAME:
		{
			const char name[] = DEVICE_NAME" Touchpad";
			return IOGetDeviceName(name, buffer, length);
		}

		case MS_IS_TOUCHPAD:
			if (buffer == NULL)
				return B_OK;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_memcpy(buffer, &fSpecs, sizeof(touchpad_specs));

		case MS_READ_TOUCHPAD:
		{
			if (length < sizeof(touchpad_read))
				return B_BUFFER_OVERFLOW;

			touchpad_read read;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&read.timeout,
					&((touchpad_read*)buffer)->timeout, sizeof(bigtime_t))
						!= B_OK) {
				return B_BAD_ADDRESS;
			}

			status_t status = _ReadEvent(&read.u.touchpad, read.timeout,
				cookie);
			if (status != B_OK)
				return status;

			read.event = MS_READ_TOUCHPAD;
			if (user_memcpy(buffer, &read, sizeof(read)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case MS_NUM_EVENTS:
			if (fReport.Device()->IsRemoved())
				return B_DEV_NOT_READY;
			return 0;

		case MS_SET_CLICKSPEED:
			// clicks are counted by movement_maker
			return B_OK;
	}

	return B_DEV_INVALID_IOCTL;
}


/*!	Waits for the next report of the pad, at most \a timeout (a negative or
	infinite one waits for ever): movement_maker relies on the timeout to end
	a tap.
*/
status_t
TouchpadProtocolHandler::_ReadEvent(touchpad_movement* event,
	bigtime_t timeout, uint32* cookie)
{
	if (fHasPendingEvent) {
		*event = fPendingEvent;
		fHasPendingEvent = false;
		return B_OK;
	}

	bigtime_t deadline = B_INFINITE_TIMEOUT;
	if (timeout >= 0 && timeout != B_INFINITE_TIMEOUT)
		deadline = system_time() + timeout;

	bool complete = false;
	while (!complete) {
		bigtime_t wait = B_INFINITE_TIMEOUT;
		if (deadline != B_INFINITE_TIMEOUT) {
			wait = deadline - system_time();
			if (wait <= 0)
				return B_TIMED_OUT;
		}

		status_t result = fReport.WaitForReport(wait);
		if (result == B_OK) {
			// a frame can take several reports; the one collected so far
			// stays across a timeout
			complete = _AddReport();
			fReport.DoneProcessing();
			continue;
		}

		if (fReport.Device()->IsRemoved())
			return B_DEV_NOT_READY;
		if (result == B_INTERRUPTED || result == B_TIMED_OUT)
			return result;
		if ((*cookie & PROTOCOL_HANDLER_COOKIE_FLAG_CLOSED) != 0)
			return B_FILE_ERROR;
		if (result != B_BUSY) {
			// a transfer that failed: try again, as the mouse handler does
			TRACE_ALWAYS("error waiting for report: %s\n", strerror(result));
			snooze(10000);
		}
		// "busy": a report of another collection came in on the same input
	}

	_MakeEvent(event);
	return B_OK;
}


/*!	Adds the contacts of the report that came in to the frame, and returns
	whether the frame is complete. As in Linux's hid-multitouch, a contact
	count other than 0 starts a frame of that many contacts, and later reports
	with a count of 0 carry the rest of them. A count of 0 when no frame is
	open is a frame of its own, with no contacts: only the button, or all
	fingers lifted.
*/
bool
TouchpadProtocolHandler::_AddReport()
{
	uint32 count = fContactSlots;
	bool hasCount = false;
	if (fContactCount != NULL && fContactCount->Extract() == B_OK
		&& fContactCount->Valid()) {
		count = fContactCount->Data();
		hasCount = true;
	}

	if (!hasCount || count > 0 || fFrameReceived >= fFrameExpected) {
		// a new frame; one that was still missing contacts is dropped
		fFrameExpected = count;
		fFrameReceived = 0;
		fFrameFingers = 0;
	}

	// the button is reported in every report of the frame
	if (fButton != NULL && fButton->Extract() == B_OK && fButton->Valid())
		fFramePressed = (fButton->Data() & 1) != 0;

	for (int i = 0; i < fContactSlots && fFrameReceived < fFrameExpected;
			i++) {
		contact& slot = fContacts[i];
		fFrameReceived++;

		// the fingers on the pad, palms (no confidence) left out
		if (slot.tip->Extract() != B_OK || !slot.tip->Valid()
			|| (slot.tip->Data() & 1) == 0) {
			continue;
		}
		if (slot.confidence != NULL && slot.confidence->Extract() == B_OK
			&& slot.confidence->Valid() && (slot.confidence->Data() & 1) == 0) {
			continue;
		}
		if (slot.x->Extract() != B_OK || slot.y->Extract() != B_OK
			|| fFrameFingers >= kMaxContacts) {
			continue;
		}

		finger& f = fFrame[fFrameFingers++];
		f.id = fFrameReceived - 1;
		if (slot.id != NULL && slot.id->Extract() == B_OK && slot.id->Valid())
			f.id = slot.id->Data();
		f.x = min_c(max_c(slot.x->Data(), fMinX), fMaxX) - fMinX;
		f.y = fMaxY - min_c(max_c(slot.y->Data(), fMinY), fMaxY);
	}

	return fFrameReceived >= fFrameExpected;
}


/*!	The button a click of the pad stands for, chosen when the pad goes down,
	as in the RMI4 driver: a finger in the bottom fifth presses the software
	button under it, left, middle (the sixth in the centre) or right, also
	while another finger rests on the pad. Otherwise one finger is a left
	click, two fingers a right one and three a middle one.
*/
uint8
TouchpadProtocolHandler::_ClickButton(int count) const
{
	uint32 width = fMaxX - fMinX;
	uint32 bottom = (fMaxY - fMinY) / 5;
	for (int i = 0; i < count; i++) {
		if (fFingers[i].y >= bottom)
			continue;
		if (fFingers[i].x > width / 12 * 7)
			return kButtonRight;
		if (fFingers[i].x > width / 12 * 5)
			return kButtonMiddle;
		return kButtonLeft;
	}

	if (count < 2)
		return kButtonLeft;
	return count >= 3 ? kButtonMiddle : kButtonRight;
}


void
TouchpadProtocolHandler::_MakeEvent(touchpad_movement* event)
{
	finger* fingers = fFrame;
	int count = fFrameFingers;
	bool pressed = fFramePressed;

	// The position is that of one finger, the active one: it stays the active
	// one until it lifts, so that a thumb landing on the pad does not move
	// the pointer.
	int active = -1;
	for (int i = 0; i < count; i++) {
		if ((int32)fingers[i].id == fActiveID)
			active = i;
	}
	bool switched = active < 0 && fActiveID >= 0 && count > 0;
	if (active < 0 && count > 0)
		active = 0;
	fActiveID = active >= 0 ? (int32)fingers[active].id : -1;

	memcpy(fFingers, fingers, sizeof(fFingers));
	fFingerCount = count;

	// the pad is one button: which one is chosen when it goes down, and kept
	// until it comes up, while the fingers change
	if (pressed) {
		if (fClickButton == 0)
			fClickButton = _ClickButton(count);
	} else
		fClickButton = 0;

	memset(event, 0, sizeof(*event));
	event->buttons = fClickButton;
	event->fingers = count >= 32 ? 0xffffffff : (1u << count) - 1;

	int reportedCount = count;
	if (fClickButton != 0 && count >= 2) {
		// While the pad is held down, a thumb pressing it and a finger moving
		// are one drag to movement_maker, not a scroll.
		event->fingers = 1;
		reportedCount = 1;
	}

	if (reportedCount == 0) {
		// x and y 0 is no contact; a width of 0 or 1 would mean 2 or 3
		// fingers
		event->fingerWidth = 4;
	} else {
		event->xPosition = max_c(fingers[active].x, 1);
		event->yPosition = max_c(fingers[active].y, 1);
		event->zPressure = kContactPressure;
		// the Synaptics width scale of movement_maker: 4 to 7 is a finger,
		// 0 and 1 mean two and three or more fingers
		if (reportedCount == 1)
			event->fingerWidth = 4;
		else
			event->fingerWidth = reportedCount == 2 ? 0 : 1;
	}

	if (switched) {
		// Another finger now gives the position: report a lift first, so
		// that movement_maker starts tracking anew instead of moving the
		// pointer by the distance between the fingers. A held button stays
		// held.
		fPendingEvent = *event;
		fHasPendingEvent = true;
		memset(event, 0, sizeof(*event));
		event->buttons = fClickButton;
		event->fingerWidth = 4;
	}
}
