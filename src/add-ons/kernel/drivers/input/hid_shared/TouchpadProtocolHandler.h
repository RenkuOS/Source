/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT license.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HID_TOUCHPAD_PROTOCOL_HANDLER_H
#define HID_TOUCHPAD_PROTOCOL_HANDLER_H


#include <keyboard_mouse_driver.h>
#include <lock.h>

#include "ProtocolHandler.h"


class HIDCollection;
class HIDReportItem;


#define HID_TOUCHPAD_MAX_FINGER_ITEMS	10
#define HID_TOUCHPAD_MAX_CONTACTS		5
#define HID_TOUCHPAD_MAX_BUTTONS		3


/*!	Handles a Windows Precision Touchpad: a digitizer touch pad collection
	that reports the contacts on the pad and its buttons. Like the touchpad
	drivers for PS/2, SMBus and Elan I2C devices it serves MS_IS_TOUCHPAD and
	MS_READ_TOUCHPAD, so that input_server's touchpad support (two finger
	scrolling, tapping, the touchpad preferences) works with it.
*/
class TouchpadProtocolHandler : public ProtocolHandler {
public:
								TouchpadProtocolHandler(HIDReport& report);
	virtual						~TouchpadProtocolHandler();

	static	bool				AddHandlers(HIDDevice& device,
									HIDCollection& collection,
									ProtocolHandler*& handlerList);

	virtual	status_t			Control(uint32* cookie, uint32 op, void* buffer,
									size_t length);

private:
			struct finger_items {
				HIDReportItem*	tip;
				HIDReportItem*	confidence;
				HIDReportItem*	contactID;
				HIDReportItem*	x;
				HIDReportItem*	y;
			};

			struct contact {
				uint32			id;
				uint32			x;
				uint32			y;
			};

	static	bool				_FindFingers(HIDReport& report,
									HIDCollection& collection,
									finger_items* fingers, uint32& count);
	static	bool				_SetDeviceMode(HIDDevice& device, uint32 mode);

			status_t			_ReadMovement(touchpad_movement* movement,
									bigtime_t timeout, uint32* cookie);
			bool				_ParseReport();
			int					_EndFrame();
			void				_TrackPosition(touchpad_movement* movement,
									int count);
			int					_ClickFingers(int count,
									const contact** presser) const;
			bool				_EmulateButtons(touchpad_movement* movement,
									int count);
			void				_ResetContact();

			HIDReport&			fReport;
			finger_items		fFingerItems[HID_TOUCHPAD_MAX_FINGER_ITEMS];
			uint32				fFingerItemCount;
			HIDReportItem*		fContactCount;
			HIDReportItem*		fButtons[HID_TOUCHPAD_MAX_BUTTONS];
			uint32				fButtonCount;

			uint32				fMinX;
			uint32				fMinY;
			uint32				fMaxX;
			uint32				fMaxY;
			touchpad_specs		fSpecs;

			mutex				fLock;

			// The frame being collected; a device in hybrid mode spreads one
			// over several reports.
			contact				fFrame[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fFrameCount;
			uint32				fFrameRemaining;
			uint32				fFrameButtons;

			// The contacts of the last complete frame, by slot. A contact
			// keeps its slot while it is on the pad.
			contact				fContacts[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fFingerMask;
			contact				fLastContacts[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fLastFingerMask;
			int32				fPositionX;
			int32				fPositionY;
			bigtime_t			fLastReportTime;
			int32				fStaleReleases;
			int32				fReadErrors;
			touchpad_movement	fLastMovement;
			int					fAnchor;
			bool				fReanchor;
			touchpad_movement	fQueuedMovement;
			bool				fHasQueuedMovement;

			// Button emulation, as in i2c_elan.
			uint32				fClickButton;
			int					fLastCount;
			int					fContactMaxFingers;
			bigtime_t			fContactStart;
			uint32				fTapX;
			uint32				fTapY;
			bool				fContactMoved;
			bool				fContactClicked;
			bool				fIgnoreContact;
			bool				fPendingRelease;
};


#endif // HID_TOUCHPAD_PROTOCOL_HANDLER_H
