/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Copyright 2026, Lionel Touati.
 * Distributed under the terms of the MIT license.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HID_TOUCHPAD_CONTACT_TRACKER_H
#define HID_TOUCHPAD_CONTACT_TRACKER_H


#include <OS.h>
#include <keyboard_mouse_driver.h>


#define HID_TOUCHPAD_MAX_CONTACTS	5

#define TOUCHPAD_BUTTON_LEFT		0x01
#define TOUCHPAD_BUTTON_RIGHT		0x02
#define TOUCHPAD_BUTTON_MIDDLE		0x04

// Release contacts if no report arrives within this interval while contacts
// are down (equivalent to Linux's MT_QUIRK_STICKY_FINGERS).
static const bigtime_t kTouchpadStaleContactTimeout = 100000;


struct touchpad_contact {
	uint32	id;
	uint32	x;
	uint32	y;
};


/*!	Tracks multi-finger touchpad contacts across frames and translates them
	into Haiku's single-position touchpad_movement events, including anchor
	switching during click-and-drag, drift correction, clickpad right/middle
	button emulation, and multi-finger tap clicks.
*/
class TouchpadContactTracker {
public:
								TouchpadContactTracker();

			void				SetGeometry(uint32 maxX, uint32 maxY,
									uint32 buttonCount);
			void				SetContactPressure(uint8 pressure)
									{ fContactPressure = pressure; }

			bool				HasActiveContacts() const
									{ return fLastFingerMask != 0; }
			bool				PendingRelease() const
									{ return fPendingRelease; }
			const touchpad_movement& LastMovement() const
									{ return fLastMovement; }

			bool				PopPendingMovement(
									touchpad_movement* movement);
			int					AssignSlotsByID(const touchpad_contact* frame,
									uint32 frameCount);
			int					AssignSlotsByProximity(
									const touchpad_contact* frame,
									uint32 frameCount);
			bool				ProcessFrame(int count, uint32 buttons,
									touchpad_movement* movement,
									bool* _immediate = NULL);
			void				CommitMovement(
									const touchpad_movement& movement);

private:
			void				_TrackPosition(touchpad_movement* movement,
									int count);
			int					_ClickFingers(int count,
									const touchpad_contact** presser) const;
			bool				_EmulateButtons(touchpad_movement* movement,
									int count);
			void				_ResetContact();

			uint32				fMaxX;
			uint32				fMaxY;
			uint32				fButtonCount;
			uint8				fContactPressure;

			// The contacts of the last complete frame, by slot. A contact
			// keeps its slot while it is on the pad.
			touchpad_contact	fContacts[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fFingerMask;
			touchpad_contact	fLastContacts[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fLastFingerMask;
			int32				fPositionX;
			int32				fPositionY;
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


#endif	// HID_TOUCHPAD_CONTACT_TRACKER_H
