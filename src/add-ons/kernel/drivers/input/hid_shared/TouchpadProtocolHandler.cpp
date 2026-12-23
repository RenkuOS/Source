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
#include "TouchpadUnits.h"

#include <new>
#include <kernel.h>
#include <stdlib.h>
#include <string.h>
#include <usb/USB_hid.h>


// The device modes of a Precision Touchpad: it reports its contacts only in
// touchpad mode.
static const uint32 kMouseDeviceMode = 0;
static const uint32 kTouchpadDeviceMode = 3;


static bool
read_item(HIDReportItem* item, uint32& value)
{
	if (item == NULL || item->Extract() != B_OK || !item->Valid())
		return false;
	value = item->Data();
	return true;
}


TouchpadProtocolHandler::TouchpadProtocolHandler(HIDReport& report)
	:
	ProtocolHandler(report.Device(), "input/touchpad/" DEVICE_PATH_SUFFIX "/",
		0),
	fReport(report),
	fFingerItemCount(0),
	fContactCount(NULL),
	fButtonCount(0),
	fHasPressure(false),
	fFrameCount(0),
	fFrameRemaining(0),
	fFrameButtons(0),
	fFramePressure(0),
	fLastReportTime(0),
	fStaleReleases(0),
	fReadErrors(0)
{
	mutex_init(&fLock, "hid touchpad");
	memset(fButtons, 0, sizeof(fButtons));
	memset(&fSpecs, 0, sizeof(fSpecs));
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
		handler->fHasPressure = true;
		for (uint32 j = 0; j < fingerCount; j++) {
			HIDReportItem* pressure = fingers[j].pressure;
			if (pressure == NULL || pressure->Signed()
				|| pressure->Maximum() <= pressure->Minimum()) {
				handler->fHasPressure = false;
			}
		}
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

		// With the physical size of the pad, movement_maker moves the
		// pointer by the same distance for a millimetre on every pad. It
		// takes the resolution of x for y too: scale y to it.
		touchpad_specs& specs = handler->fSpecs;
		uint32 width = hid_touchpad_physical_size(x->PhysicalMinimum(),
			x->PhysicalMaximum(), x->UnitExponent(), x->Unit());
		uint32 height = hid_touchpad_physical_size(y->PhysicalMinimum(),
			y->PhysicalMaximum(), y->UnitExponent(), y->Unit());
		handler->fScaledMaxY = handler->fMaxY;
		if (width != 0 && height != 0 && handler->fMaxX <= INT16_MAX) {
			uint64 scaledMaxY = (uint64)height * handler->fMaxX / width;
			if (scaledMaxY > 0 && scaledMaxY <= INT16_MAX) {
				handler->fScaledMaxY = (uint32)scaledMaxY;
				specs.width = width;
			}
		}

		handler->fTracker.SetGeometry(handler->fMaxX, handler->fScaledMaxY,
			handler->fButtonCount);

		specs.areaStartX = 0;
		specs.areaEndX = handler->fMaxX;
		specs.areaStartY = 0;
		specs.areaEndY = handler->fScaledMaxY;
		// The Synaptics driver uses 55 for a pad about 4000 units wide.
		specs.edgeMotionWidth = max_c(handler->fMaxX * 55 / 4000, 1);
		// Without a tip pressure, minPressure and realMaxPressure are the
		// same: movement_maker then knows the pressure says nothing about
		// how light a touch was, and lets the tap sensitivity limit how long
		// a tap may last instead.
		specs.minPressure = 0;
		specs.realMaxPressure = handler->fHasPressure
			? HID_TOUCHPAD_MAX_PRESSURE : 0;
		specs.maxPressure = 255;

		TRACE_ALWAYS("touchpad: report %u, %" B_PRIu32 " contacts, %" B_PRIu32
			"x%" B_PRIu32 ", %" B_PRIu32 " button%s%s%s\n", inputReport->ID(),
			fingerCount, handler->fMaxX, handler->fMaxY, handler->fButtonCount,
			handler->fButtonCount == 1 ? "" : "s",
			handler->fContactCount != NULL ? "" : ", no contact count",
			handler->fHasPressure ? ", pressure" : ", no pressure");
		if (specs.width != 0) {
			TRACE_ALWAYS("touchpad: %" B_PRIu32 ".%" B_PRIu32 " x %" B_PRIu32
				".%" B_PRIu32 " mm, y scaled to %" B_PRIu32 "\n", width / 10,
				width % 10, height / 10, height % 10, handler->fScaledMaxY);
		} else {
			TRACE_ALWAYS("touchpad: no usable physical size (x unit 0x%"
				B_PRIx32 ", exponent %u, %" B_PRId32 "..%" B_PRId32 ")\n",
				x->Unit(), x->UnitExponent(), x->PhysicalMinimum(),
				x->PhysicalMaximum());
		}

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
					case B_HID_UID_DIG_TIP_PRESSURE:
						finger.pressure = item;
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

		if (fTracker.PopPendingMovement(movement))
			return B_OK;

		now = system_time();
		bigtime_t wait = deadline == B_INFINITE_TIMEOUT
			? B_INFINITE_TIMEOUT : max_c(deadline - now, 0);
		bool contactsDown = fTracker.HasActiveContacts();
		bigtime_t staleTime = fLastReportTime + kTouchpadStaleContactTimeout;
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

		int count = fTracker.AssignSlotsByID(fFrame, fFrameCount);
		fFrameCount = 0;
		if (fHasPressure)
			fTracker.SetContactPressure(fFramePressure);
		if (!fTracker.ProcessFrame(count, fFrameButtons, movement))
			continue;

		fTracker.CommitMovement(*movement);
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
		fFramePressure = 1;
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

		// The position is that of one contact, but which one is decided
		// later; the hardest pressed is good enough for the tap test.
		uint32 pressure;
		if (fHasPressure && read_item(items.pressure, pressure)) {
			fFramePressure = max_c(fFramePressure, hid_touchpad_pressure(
				pressure, items.pressure->Minimum(),
				items.pressure->Maximum()));
		}

		// movement_maker expects y to grow upwards, as on Synaptics pads.
		touchpad_contact& c = fFrame[fFrameCount++];
		c.id = id;
		c.x = min_c(max_c(x, fMinX) - fMinX, fMaxX);
		c.y = fMaxY - min_c(max_c(y, fMinY) - fMinY, fMaxY);
		if (fScaledMaxY != fMaxY)
			c.y = (uint32)((uint64)c.y * fScaledMaxY / fMaxY);
	}

	return fFrameRemaining == 0;
}
