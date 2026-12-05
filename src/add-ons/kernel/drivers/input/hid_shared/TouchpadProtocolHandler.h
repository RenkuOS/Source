/*
 * Copyright 2026, atomozero <bernardi.andrea@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef TOUCHPAD_PROTOCOL_HANDLER_H
#define TOUCHPAD_PROTOCOL_HANDLER_H


#include <keyboard_mouse_driver.h>

#include "ProtocolHandler.h"


class HIDCollection;
class HIDParser;
class HIDReport;
class HIDReportItem;


// A Windows Precision Touchpad: an input report with a contact count and one
// or more finger collections, each with a contact ID, a tip switch, a
// confidence and absolute X and Y. A pad with fewer finger collections than
// fingers on it sends a frame in several reports ("hybrid" mode). The contacts
// of a frame are turned into one touchpad_movement event of movement_maker,
// as the RMI4 driver does.
class TouchpadProtocolHandler : public ProtocolHandler {
public:
								TouchpadProtocolHandler(HIDReport& report);

	static	void				AddHandlers(HIDDevice& device,
									HIDCollection& collection,
									ProtocolHandler*& handlerList);
	static	bool				IsPrecisionTouchpad(HIDReport& report);
	static	bool				HasPrecisionTouchpad(HIDParser& parser);

	virtual	status_t			Control(uint32* cookie, uint32 op,
									void* buffer, size_t length);

private:
	static	const int			kMaxContacts = 5;

			struct contact {
				HIDReportItem*	id;
				HIDReportItem*	tip;
				HIDReportItem*	confidence;
				HIDReportItem*	x;
				HIDReportItem*	y;
			};

			struct finger {
				uint32			id;
				uint32			x;
				uint32			y;
			};

			void				_CollectContacts();
			status_t			_ReadEvent(touchpad_movement* event,
									bigtime_t timeout, uint32* cookie);
			bool				_AddReport();
			void				_MakeEvent(touchpad_movement* event);
			uint8				_ClickButton(int count) const;

			HIDReport&			fReport;
			contact				fContacts[kMaxContacts];
			int					fContactSlots;
			HIDReportItem*		fContactCount;
			HIDReportItem*		fButton;

			uint32				fMinX;
			uint32				fMaxX;
			uint32				fMinY;
			uint32				fMaxY;
			touchpad_specs		fSpecs;

			// the frame being collected
			finger				fFrame[kMaxContacts];
			int					fFrameFingers;
			uint32				fFrameExpected;
			uint32				fFrameReceived;
			bool				fFramePressed;

			finger				fFingers[kMaxContacts];
			int					fFingerCount;
			int32				fActiveID;
			uint8				fClickButton;

			bool				fHasPendingEvent;
			touchpad_movement	fPendingEvent;
};


#endif // TOUCHPAD_PROTOCOL_HANDLER_H
