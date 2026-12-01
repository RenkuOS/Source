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


// A Windows Precision Touchpad: one input report with a contact count and a
// finger collection per contact, each with a contact ID, a tip switch, a
// confidence and absolute X and Y. The contacts are turned into the
// touchpad_movement events of movement_maker, as the RMI4 driver does.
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

			finger				fFingers[kMaxContacts];
			int					fFingerCount;
			int32				fActiveID;
			uint8				fClickButton;

			bool				fHasPendingEvent;
			touchpad_movement	fPendingEvent;
};


#endif // TOUCHPAD_PROTOCOL_HANDLER_H
