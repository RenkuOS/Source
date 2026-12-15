/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT license.
 *
 * SPDX-License-Identifier: MIT
 */


//!	Windows Precision Touchpad support for the HID drivers.


#include "Driver.h"
#include "TouchpadProtocolHandler.h"

#include "HIDCollection.h"
#include "HIDDevice.h"
#include "HIDReport.h"
#include "HIDReportItem.h"

#include <new>
#include <kernel.h>
#include <stdlib.h>
#include <string.h>
#include <usb/USB_hid.h>


// The device modes of a Precision Touchpad: it reports its contacts only in
// touchpad mode.
static const uint32 kMouseDeviceMode = 0;
static const uint32 kTouchpadDeviceMode = 3;

// A Precision Touchpad sends reports at its scan rate for as long as a
// contact is on the pad. The input thread of i2c_hid reads every report, and
// a report that comes while nobody waits for it is lost: when that was the
// last one, the contacts would stay down. Like Linux does for these devices
// (MT_QUIRK_STICKY_FINGERS), they are released after this time without a
// report.
static const bigtime_t kStaleContactTimeout = 100000;

// The pads report no pressure. movement_maker wants one to detect a touch and
// a tap; this one works with all tap sensitivity settings but the lowest.
static const uint8 kContactPressure = 40;

// A touch of two or more fingers that ends within this time, without moving
// or pressing the pad, is a tap for the right (or middle) button.
static const bigtime_t kMultiFingerTapTimeout = 250000;

// While the pad is pressed, the position changes to another finger when that
// one moves by this much more in a report than the finger followed so far.
static const int32 kAnchorSwitchMovement = 3;

#define BUTTON_LEFT		0x01
#define BUTTON_RIGHT	0x02
#define BUTTON_MIDDLE	0x04


static bool
read_item(HIDReportItem* item, uint32& value)
{
	if (item == NULL || item->Extract() != B_OK || !item->Valid())
		return false;
	value = item->Data();
	return true;
}


//!	Returns a step towards \a error that is at most half of \a movement.
static int32
pull_towards(int32 error, int32 movement)
{
	int32 limit = abs(movement) / 2;
	return min_c(max_c(error, -limit), limit);
}


TouchpadProtocolHandler::TouchpadProtocolHandler(HIDReport& report)
	:
	ProtocolHandler(report.Device(), "input/touchpad/" DEVICE_PATH_SUFFIX "/",
		0),
	fReport(report),
	fFingerItemCount(0),
	fContactCount(NULL),
	fButtonCount(0),
	fFrameCount(0),
	fFrameRemaining(0),
	fFrameButtons(0),
	fFingerMask(0),
	fLastFingerMask(0),
	fPositionX(0),
	fPositionY(0),
	fLastReportTime(0),
	fStaleReleases(0),
	fReadErrors(0),
	fAnchor(-1),
	fReanchor(false),
	fHasQueuedMovement(false)
{
	mutex_init(&fLock, "hid touchpad");
	_ResetContact();
	memset(fContacts, 0, sizeof(fContacts));
	memset(fLastContacts, 0, sizeof(fLastContacts));
	memset(fButtons, 0, sizeof(fButtons));
	memset(&fSpecs, 0, sizeof(fSpecs));
	memset(&fLastMovement, 0, sizeof(fLastMovement));
	memset(&fQueuedMovement, 0, sizeof(fQueuedMovement));
	fLastMovement.fingerWidth = 4;
}


TouchpadProtocolHandler::~TouchpadProtocolHandler()
{
	mutex_destroy(&fLock);
}


/*!	Adds a handler for each input report of a digitizer touch pad collection
	that has contacts with a position. Returns whether it added one; the
	collection then needs no other handler.
*/
/*static*/ bool
TouchpadProtocolHandler::AddHandlers(HIDDevice& device,
	HIDCollection& collection, ProtocolHandler*& handlerList)
{
	if (collection.UsagePage() != B_HID_USAGE_PAGE_DIGITIZER
		|| collection.UsageID() != B_HID_UID_DIG_TOUCH_PAD) {
		return false;
	}

	HIDParser& parser = device.Parser();
	uint32 maxReportCount = parser.CountReports(HID_REPORT_TYPE_INPUT);
	if (maxReportCount == 0)
		return false;

	uint32 inputReportCount = 0;
	HIDReport* inputReports[maxReportCount];
	collection.BuildReportList(HID_REPORT_TYPE_INPUT, inputReports,
		inputReportCount);

	bool modeSet = false;
	bool added = false;
	for (uint32 i = 0; i < inputReportCount; i++) {
		HIDReport* inputReport = inputReports[i];

		finger_items fingers[HID_TOUCHPAD_MAX_FINGER_ITEMS];
		uint32 fingerCount = 0;
		if (!_FindFingers(*inputReport, collection, fingers, fingerCount))
			continue;

		// The contacts are only reported in touchpad mode. Without it, the
		// device stays a mouse, and the other handlers take it.
		if (!modeSet) {
			if (!_SetDeviceMode(device, kTouchpadDeviceMode)) {
				TRACE_ALWAYS("touchpad: cannot switch to touchpad mode, "
					"using the device as a mouse\n");
				return false;
			}
			modeSet = true;
		}

		TouchpadProtocolHandler* handler
			= new(std::nothrow) TouchpadProtocolHandler(*inputReport);
		if (handler == NULL) {
			TRACE_ALWAYS("touchpad: no memory for the handler\n");
			continue;
		}

		memcpy(handler->fFingerItems, fingers, sizeof(fingers));
		handler->fFingerItemCount = fingerCount;
		handler->fContactCount = inputReport->FindItem(
			B_HID_USAGE_PAGE_DIGITIZER, B_HID_UID_DIG_CONTACT_COUNT);

		for (uint32 j = 0; j < inputReport->CountItems(); j++) {
			HIDReportItem* item = inputReport->ItemAt(j);
			if (item == NULL || !item->HasData()
				|| item->UsagePage() != B_HID_USAGE_PAGE_BUTTON
				|| item->UsageID() < 1
				|| item->UsageID() > HID_TOUCHPAD_MAX_BUTTONS) {
				continue;
			}
			handler->fButtons[item->UsageID() - 1] = item;
			handler->fButtonCount = max_c(handler->fButtonCount,
				(uint32)item->UsageID());
		}

		HIDReportItem* x = fingers[0].x;
		HIDReportItem* y = fingers[0].y;
		handler->fMinX = x->Minimum();
		handler->fMaxX = x->Maximum() - x->Minimum();
		handler->fMinY = y->Minimum();
		handler->fMaxY = y->Maximum() - y->Minimum();

		touchpad_specs& specs = handler->fSpecs;
		specs.areaStartX = 0;
		specs.areaEndX = handler->fMaxX;
		specs.areaStartY = 0;
		specs.areaEndY = handler->fMaxY;
		// The Synaptics driver uses 55 for a pad about 4000 units wide.
		specs.edgeMotionWidth = max_c(handler->fMaxX * 55 / 4000, 1);
		specs.minPressure = 0;
		specs.realMaxPressure = 50;
		specs.maxPressure = 255;

		TRACE_ALWAYS("touchpad: report %u, %" B_PRIu32 " contacts, %" B_PRIu32
			"x%" B_PRIu32 ", %" B_PRIu32 " button%s%s\n", inputReport->ID(),
			fingerCount, handler->fMaxX, handler->fMaxY, handler->fButtonCount,
			handler->fButtonCount == 1 ? "" : "s",
			handler->fContactCount != NULL ? "" : ", no contact count");

		handler->SetNextHandler(handlerList);
		handlerList = handler;
		added = true;
	}

	// The other handlers take the device if this one could not: it only
	// reports as a mouse in mouse mode.
	if (modeSet && !added)
		_SetDeviceMode(device, kMouseDeviceMode);

	return added;
}


/*!	Finds the contacts of a report: the finger collections of the touch pad
	collection with a tip switch and an absolute position in this report.
*/
/*static*/ bool
TouchpadProtocolHandler::_FindFingers(HIDReport& report,
	HIDCollection& collection, finger_items* fingers, uint32& count)
{
	count = 0;
	uint32 logicalCount = collection.CountChildrenFlat(COLLECTION_LOGICAL);
	for (uint32 i = 0; i < logicalCount; i++) {
		HIDCollection* child = collection.ChildAtFlat(COLLECTION_LOGICAL, i);
		if (child == NULL || child->UsagePage() != B_HID_USAGE_PAGE_DIGITIZER
			|| child->UsageID() != B_HID_UID_DIG_FINGER) {
			continue;
		}

		finger_items finger = {};
		for (uint32 j = 0; j < child->CountItems(); j++) {
			HIDReportItem* item = child->ItemAt(j);
			if (item == NULL || item->Report() != &report || !item->HasData())
				continue;

			if (item->UsagePage() == B_HID_USAGE_PAGE_GENERIC_DESKTOP) {
				if (item->UsageID() == B_HID_UID_GD_X && finger.x == NULL)
					finger.x = item;
				else if (item->UsageID() == B_HID_UID_GD_Y && finger.y == NULL)
					finger.y = item;
			} else if (item->UsagePage() == B_HID_USAGE_PAGE_DIGITIZER) {
				switch (item->UsageID()) {
					case B_HID_UID_DIG_TIP_SWITCH:
						finger.tip = item;
						break;
					case B_HID_UID_DIG_TOUCH_VALID:
						// "Confidence": false for a palm.
						finger.confidence = item;
						break;
					case B_HID_UID_DIG_CONTACT_IDENTIFIER:
						finger.contactID = item;
						break;
				}
			}
		}

		if (finger.tip == NULL || finger.x == NULL || finger.y == NULL
			|| finger.x->Relative() || finger.y->Relative()
			|| finger.x->Signed() || finger.y->Signed()
			|| finger.x->Maximum() <= finger.x->Minimum()
			|| finger.y->Maximum() <= finger.y->Minimum()) {
			continue;
		}

		if (count == HID_TOUCHPAD_MAX_FINGER_ITEMS)
			break;
		fingers[count++] = finger;
	}

	return count > 0;
}


/*static*/ bool
TouchpadProtocolHandler::_SetDeviceMode(HIDDevice& device, uint32 mode)
{
	HIDParser& parser = device.Parser();
	for (uint32 i = 0; i < parser.CountReports(HID_REPORT_TYPE_FEATURE); i++) {
		HIDReport* report = parser.ReportAt(HID_REPORT_TYPE_FEATURE, i);
		HIDReportItem* deviceMode = report->FindItem(B_HID_USAGE_PAGE_DIGITIZER,
			B_HID_UID_DIG_DEVICE_MODE);
		if (deviceMode == NULL)
			continue;

		deviceMode->SetData(mode);
		status_t status = report->SendReport();
		if (status != B_OK) {
			TRACE_ALWAYS("touchpad: setting the device mode failed: %s\n",
				strerror(status));
			return false;
		}
		return true;
	}

	return false;
}


status_t
TouchpadProtocolHandler::Control(uint32* cookie, uint32 op, void* buffer,
	size_t length)
{
	switch (op) {
		case B_GET_DEVICE_NAME:
			return IOGetDeviceName(DEVICE_NAME " Touchpad", buffer, length);

		case MS_IS_TOUCHPAD:
			if (buffer == NULL)
				return B_OK;
			if (length < sizeof(fSpecs))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_memcpy(buffer, &fSpecs, sizeof(fSpecs));

		case MS_READ_TOUCHPAD:
		{
			touchpad_read read;
			if (length < sizeof(touchpad_read))
				return B_BUFFER_OVERFLOW;

			// all of it is copied out, don't leak kernel stack contents
			memset(&read, 0, sizeof(read));
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&read.timeout,
					&((touchpad_read*)buffer)->timeout,
					sizeof(bigtime_t)) != B_OK) {
				return B_BAD_ADDRESS;
			}

			read.event = MS_READ_TOUCHPAD;

			mutex_lock(&fLock);
			status_t status = _ReadMovement(&read.u.touchpad, read.timeout,
				cookie);
			mutex_unlock(&fLock);
			if (status != B_OK)
				return status;

			if (user_memcpy(buffer, &read, sizeof(read)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case MS_NUM_EVENTS:
			if (fReport.Device()->IsRemoved())
				return B_DEV_NOT_READY;
			// we are always on demand, so 0 queued events
			return 0;
	}

	return B_DEV_INVALID_IOCTL;
}


status_t
TouchpadProtocolHandler::_ReadMovement(touchpad_movement* movement,
	bigtime_t timeout, uint32* cookie)
{
	bigtime_t now = system_time();
	bigtime_t deadline = timeout < 0 || timeout >= B_INFINITE_TIMEOUT - now
		? B_INFINITE_TIMEOUT : now + timeout;

	while (true) {
		if (fReport.Device()->IsRemoved())
			return B_DEV_NOT_READY;
		if ((*cookie & PROTOCOL_HANDLER_COOKIE_FLAG_CLOSED) != 0)
			return B_FILE_ERROR;

		if (fPendingRelease) {
			// Second half of an emulated tap click.
			fPendingRelease = false;
			memset(movement, 0, sizeof(*movement));
			movement->fingerWidth = 4;
			fLastMovement = *movement;
			return B_OK;
		}

		if (fHasQueuedMovement) {
			// The frame after the pad was reported untouched for a change
			// of the finger the position follows.
			fHasQueuedMovement = false;
			*movement = fQueuedMovement;
			fLastMovement = *movement;
			return B_OK;
		}

		now = system_time();
		bigtime_t wait = deadline == B_INFINITE_TIMEOUT
			? B_INFINITE_TIMEOUT : max_c(deadline - now, 0);
		bool contactsDown = fLastFingerMask != 0;
		bigtime_t staleTime = fLastReportTime + kStaleContactTimeout;
		bool mayGoStale = contactsDown
			&& (wait == B_INFINITE_TIMEOUT || now + wait >= staleTime);
		if (mayGoStale)
			wait = max_c(staleTime - now, 0);

		status_t status = fReport.WaitForReport(wait);
		if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
			if (!mayGoStale)
				return B_TIMED_OUT;

			if (fStaleReleases++ < 10) {
				TRACE_ALWAYS("touchpad: no report for %" B_PRIdBIGTIME
					" ms with contacts down, releasing them\n",
					(system_time() - fLastReportTime) / 1000);
			}
			fFrameCount = 0;
			fFrameRemaining = 0;
			fFrameButtons = 0;
		} else if (status == B_INTERRUPTED) {
			return status;
		} else if (status != B_OK) {
			// "busy" happens when other reports come in on the same input as
			// ours
			if (status != B_BUSY) {
				if (fReadErrors++ < 10) {
					TRACE_ALWAYS("touchpad: error waiting for report: %s\n",
						strerror(status));
				}
				snooze(10000);
			}
			continue;
		} else {
			fLastReportTime = system_time();
			bool complete = _ParseReport();
			fReport.DoneProcessing();
			if (!complete)
				continue;
		}

		int count = _EndFrame();
		memset(movement, 0, sizeof(*movement));
		movement->buttons = fFrameButtons;
		_TrackPosition(movement, count);
		if (!_EmulateButtons(movement, count))
			continue;

		if (fReanchor) {
			fReanchor = false;
			if (movement->buttons != 0 && !fPendingRelease) {
				fQueuedMovement = *movement;
				fHasQueuedMovement = true;
				uint8 buttons = movement->buttons;
				memset(movement, 0, sizeof(*movement));
				movement->buttons = buttons;
				movement->fingerWidth = 4;
				fLastMovement = *movement;
				return B_OK;
			}
		}

		// A touchpad sends reports at its scan rate while a finger rests on
		// it. movement_maker takes an unchanged position for the end of a
		// movement and drops what it has gathered of it, which loses slow
		// movements; only pass on changes.
		if (!fPendingRelease
			&& memcmp(movement, &fLastMovement, sizeof(*movement)) == 0) {
			continue;
		}
		fLastMovement = *movement;
		return B_OK;
	}
}


/*!	Reads the contacts of a report into the frame. A device in hybrid mode
	gives the number of contacts of the frame in its first report, and 0 in
	the others. Returns whether the frame is complete.
*/
bool
TouchpadProtocolHandler::_ParseReport()
{
	uint32 contactCount = fFingerItemCount;
	if (fContactCount != NULL && !read_item(fContactCount, contactCount))
		contactCount = 0;

	if (fContactCount == NULL || contactCount > 0 || fFrameRemaining == 0) {
		// a new frame
		fFrameCount = 0;
		fFrameRemaining = contactCount;

		fFrameButtons = 0;
		for (uint32 i = 0; i < HID_TOUCHPAD_MAX_BUTTONS; i++) {
			uint32 pressed;
			if (read_item(fButtons[i], pressed) && (pressed & 1) != 0)
				fFrameButtons |= 1 << i;
		}
	}

	uint32 records = min_c(fFrameRemaining, fFingerItemCount);
	for (uint32 i = 0; i < records; i++) {
		fFrameRemaining--;
		const finger_items& items = fFingerItems[i];

		uint32 tip, confidence, x, y;
		if (!read_item(items.tip, tip) || (tip & 1) == 0)
			continue;
		if (read_item(items.confidence, confidence) && (confidence & 1) == 0)
			continue;
		if (!read_item(items.x, x) || !read_item(items.y, y))
			continue;

		uint32 id = i;
		if (items.contactID != NULL && !read_item(items.contactID, id))
			continue;

		if (fFrameCount == HID_TOUCHPAD_MAX_CONTACTS)
			continue;

		// movement_maker expects y to grow upwards, as on Synaptics pads.
		contact& c = fFrame[fFrameCount++];
		c.id = id;
		c.x = min_c(max_c(x, fMinX) - fMinX, fMaxX);
		c.y = fMaxY - min_c(max_c(y, fMinY) - fMinY, fMaxY);
	}

	return fFrameRemaining == 0;
}


/*!	Puts the contacts of the complete frame into their slots: a contact that
	was on the pad already keeps its slot. Returns the number of contacts.
*/
int
TouchpadProtocolHandler::_EndFrame()
{
	contact contacts[HID_TOUCHPAD_MAX_CONTACTS];
	uint32 mask = 0;
	bool placed[HID_TOUCHPAD_MAX_CONTACTS] = {};

	for (uint32 i = 0; i < fFrameCount; i++) {
		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((fLastFingerMask & (1 << slot)) == 0
				|| (mask & (1 << slot)) != 0
				|| fLastContacts[slot].id != fFrame[i].id) {
				continue;
			}
			contacts[slot] = fFrame[i];
			mask |= 1 << slot;
			placed[i] = true;
			break;
		}
	}

	// A new contact takes a slot that was free in the last frame too, so it
	// is not taken for the one that just left it.
	for (uint32 i = 0; i < fFrameCount; i++) {
		if (placed[i])
			continue;
		int freeSlot = -1;
		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((mask & (1 << slot)) != 0)
				continue;
			if ((fLastFingerMask & (1 << slot)) == 0) {
				freeSlot = slot;
				break;
			}
			if (freeSlot < 0)
				freeSlot = slot;
		}
		if (freeSlot < 0)
			break;
		contacts[freeSlot] = fFrame[i];
		mask |= 1 << freeSlot;
	}

	fFingerMask = mask;
	int count = 0;
	for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
		if ((mask & (1 << slot)) != 0) {
			fContacts[slot] = contacts[slot];
			count++;
		}
	}

	fFrameCount = 0;
	return count;
}


/*!	Reports one position for all contacts, as i2c_elan does: it follows the
	contacts that were down in the last frame too. Averaging them instead
	would make the position jump whenever a finger is added or lifted, as at
	the end of every two finger scroll, and movement_maker would move the
	cursor by that much.
*/
void
TouchpadProtocolHandler::_TrackPosition(touchpad_movement* movement,
	int count)
{
	uint32 common = fFingerMask & fLastFingerMask;
	uint32 sumX = 0, sumY = 0;
	int32 deltaX = 0, deltaY = 0, moved = -1;
	int32 moves[HID_TOUCHPAD_MAX_CONTACTS] = {};
	int followed = -1;
	for (int i = 0; i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1 << i)) == 0)
			continue;
		sumX += fContacts[i].x;
		sumY += fContacts[i].y;

		if ((common & (1 << i)) == 0)
			continue;
		// Follow the contact that moved most, so that a thumb resting on
		// the pad does not slow down the finger dragging next to it.
		int32 dx = (int32)fContacts[i].x - (int32)fLastContacts[i].x;
		int32 dy = (int32)fContacts[i].y - (int32)fLastContacts[i].y;
		moves[i] = abs(dx) + abs(dy);
		if (moves[i] > moved) {
			moved = moves[i];
			deltaX = dx;
			deltaY = dy;
			followed = i;
		}
	}

	if (movement->buttons != 0 && count > 0) {
		// While the pad is pressed, typically by a thumb at its bottom with
		// another finger dragging, the position is that of the finger that
		// moves. Following its movement from where the thumb is instead
		// would reach the edge of the pad long before the finger does, and
		// stop the drag there. When the position changes to another
		// finger, _ReadMovement() first reports the pad as untouched with
		// the button still down: movement_maker then starts a new movement
		// from there, and the pointer does not jump.
		int anchor = fAnchor;
		if (anchor < 0 || (fFingerMask & (1 << anchor)) == 0) {
			anchor = followed;
			for (int i = 0; anchor < 0 && i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
				if ((fFingerMask & (1 << i)) != 0)
					anchor = i;
			}
		} else if (followed >= 0 && followed != anchor
			&& moves[followed] >= moves[anchor] + kAnchorSwitchMovement) {
			anchor = followed;
		}
		int32 x = fContacts[anchor].x;
		int32 y = fContacts[anchor].y;
		if (anchor != fAnchor && fLastFingerMask != 0
			&& abs(x - fPositionX) + abs(y - fPositionY) > 2) {
			fReanchor = true;
		}
		fAnchor = anchor;
		fPositionX = x;
		fPositionY = y;
	} else if (count > 0 && fLastFingerMask == 0) {
		fAnchor = -1;
		fPositionX = sumX / count;
		fPositionY = sumY / count;
	} else {
		fAnchor = -1;

		// When every contact was swapped for another at once, there is
		// nothing to follow; hold the position.
		fPositionX += deltaX;
		fPositionY += deltaY;

		// The position drifts away from the finger when it starts as the
		// average of several contacts, follows another one for a while, or
		// holds while the touchpad renumbers a contact. Since it is kept
		// on the pad, it would then reach the edge before the finger, and
		// the pointer stop there. With one finger, pull it back to that
		// finger by up to half of each movement: the pointer moves a bit
		// slower or faster for a while, and does not jump. Two finger
		// scrolling is left alone.
		if (followed >= 0 && count == 1) {
			fPositionX += pull_towards((int32)fContacts[followed].x
				- fPositionX, deltaX);
			fPositionY += pull_towards((int32)fContacts[followed].y
				- fPositionY, deltaY);
		}

		fPositionX = min_c(max_c(fPositionX, 0), (int32)fMaxX);
		fPositionY = min_c(max_c(fPositionY, 0), (int32)fMaxY);
	}

	memcpy(fLastContacts, fContacts, sizeof(fLastContacts));
	fLastFingerMask = fFingerMask;

	movement->fingers = fFingerMask;
	if (count == 0) {
		// A width of 0 or 1 would read as two or three fingers.
		movement->fingerWidth = 4;
		return;
	}

	// movement_maker reads 0, 0 as no touch.
	movement->xPosition = max_c(fPositionX, 1);
	movement->yPosition = fPositionY;
	movement->zPressure = kContactPressure;
	// movement_maker follows the Synaptics width scale: 4 to 7 is a finger,
	// 8 and up a palm, 0 and 1 mean two and three fingers. Palms are already
	// left out by their confidence.
	if (count == 1)
		movement->fingerWidth = 5;
	else
		movement->fingerWidth = count == 2 ? 0 : 1;
}


/*!	Counts the fingers of a click. A thumb pressing the bottom of the pad
	while another finger rests higher up is a one finger click, so that a
	thumb can click and the other finger drag. Returns the contact that
	presses the pad: the lowest.
*/
int
TouchpadProtocolHandler::_ClickFingers(int count,
	const contact** presser) const
{
	const contact* lowest = NULL;
	int low = 0;
	for (int i = 0; i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1 << i)) == 0)
			continue;
		if (lowest == NULL || fContacts[i].y < lowest->y)
			lowest = &fContacts[i];
		if (fContacts[i].y < fMaxY / 5)
			low++;
	}

	*presser = lowest;
	if (count == 2 && low == 1)
		return 1;
	return count;
}


/*!	Turns the single button under a clickpad into right and middle buttons
	too, and multi finger taps into right and middle clicks, as i2c_elan
	does. Returns false when the movement is not to be reported.
*/
bool
TouchpadProtocolHandler::_EmulateButtons(touchpad_movement* movement,
	int count)
{
	bigtime_t now = system_time();

	if (fIgnoreContact) {
		// The rest of a touch that was already reported as a tap.
		if (count == 0)
			_ResetContact();
		return false;
	}

	if (count > 0 && fLastCount == 0) {
		fContactStart = now;
		fContactMaxFingers = 0;
		fContactMoved = false;
		fContactClicked = false;
	}
	fLastCount = count;

	if (count >= 2) {
		uint32 slop = max_c(fMaxX / 30, 1);
		if (fContactMaxFingers < 2) {
			fTapX = movement->xPosition;
			fTapY = movement->yPosition;
		} else if (abs((int32)movement->xPosition - (int32)fTapX) > (int32)slop
			|| abs((int32)movement->yPosition - (int32)fTapY) > (int32)slop) {
			fContactMoved = true;
		}
	}
	fContactMaxFingers = max_c(fContactMaxFingers, count);

	if (movement->buttons != 0)
		fContactClicked = true;

	// A clickpad clicks as one button. Like Chrome OS, a click with two
	// fingers, or with one finger in the bottom right corner, is a right
	// click, and one with three fingers a middle click. The button is chosen
	// when the pad goes down and kept until it comes up again. A pad with
	// buttons of its own reports them as they are.
	if (fButtonCount <= 1) {
		if ((movement->buttons & BUTTON_LEFT) != 0) {
			if (fClickButton == 0) {
				const contact* presser = NULL;
				int fingers = _ClickFingers(count, &presser);
				if (fingers >= 3)
					fClickButton = BUTTON_MIDDLE;
				else if (fingers == 2)
					fClickButton = BUTTON_RIGHT;
				else if (fingers == 1 && presser != NULL
					&& presser->y < fMaxY / 5 && presser->x > fMaxX / 2)
					fClickButton = BUTTON_RIGHT;
				else
					fClickButton = BUTTON_LEFT;
			}
			movement->buttons
				= (movement->buttons & ~BUTTON_LEFT) | fClickButton;
		} else
			fClickButton = 0;
	}

	// After a click, the rest of the touch is one finger to movement_maker,
	// even with more on the pad: it would scroll instead of drag, and turn
	// a held left button into the right one when a second finger comes.
	if (fContactClicked && count >= 2) {
		movement->fingers &= -movement->fingers;
		movement->fingerWidth = 5;
	}

	// Tapping with two fingers is a right click, with three a middle click.
	// It is reported as soon as the fingers start to lift; the rest of the
	// touch is dropped so movement_maker does not see a one finger tap.
	if (fContactMaxFingers >= 2 && count < 2 && !fContactMoved
		&& !fContactClicked && now - fContactStart < kMultiFingerTapTimeout) {
		uint32 button = fContactMaxFingers == 2 ? BUTTON_RIGHT : BUTTON_MIDDLE;
		_ResetContact();
		fIgnoreContact = count > 0;
		fLastCount = count;
		memset(movement, 0, sizeof(*movement));
		movement->buttons = button;
		movement->fingerWidth = 4;
		fPendingRelease = true;
	}

	return true;
}


void
TouchpadProtocolHandler::_ResetContact()
{
	fClickButton = 0;
	fLastCount = 0;
	fContactMaxFingers = 0;
	fContactStart = 0;
	fTapX = fTapY = 0;
	fContactMoved = false;
	fContactClicked = false;
	fIgnoreContact = false;
	fPendingRelease = false;
}
