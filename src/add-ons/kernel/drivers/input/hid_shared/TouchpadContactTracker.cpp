/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Copyright 2026, Lionel Touati.
 * Distributed under the terms of the MIT license.
 *
 * SPDX-License-Identifier: MIT
 */


//!	Shared touchpad contact tracking and clickpad button emulation for HID
//!	touchpad protocol handlers.


#include "TouchpadContactTracker.h"

#include <stdlib.h>
#include <string.h>


// The pressure of a contact when the handler does not set one with
// SetContactPressure(): most pads report none. movement_maker wants one to
// detect a touch and a tap; this one works with all tap sensitivity settings
// but the lowest.
static const uint8 kContactPressure = 40;

// While the pad is pressed, the position changes to another finger when that
// one moves by this much more in a report than the finger followed so far.
static const int32 kAnchorSwitchMovement = 3;


//!	Returns a step towards \a error that is at most half of \a movement.
static int32
pull_towards(int32 error, int32 movement)
{
	int32 limit = abs(movement) / 2;
	return min_c(max_c(error, -limit), limit);
}


TouchpadContactTracker::TouchpadContactTracker()
	:
	fMaxX(0),
	fMaxY(0),
	fButtonCount(1),
	fContactPressure(kContactPressure),
	fFingerMask(0),
	fLastFingerMask(0),
	fPositionX(0),
	fPositionY(0),
	fAnchor(-1),
	fReanchor(false),
	fHasQueuedMovement(false)
{
	_ResetContact();
	memset(fContacts, 0, sizeof(fContacts));
	memset(fLastContacts, 0, sizeof(fLastContacts));
	memset(&fLastMovement, 0, sizeof(fLastMovement));
	memset(&fQueuedMovement, 0, sizeof(fQueuedMovement));
	fLastMovement.fingerWidth = 4;
}


void
TouchpadContactTracker::SetGeometry(uint32 maxX, uint32 maxY,
	uint32 buttonCount)
{
	fMaxX = maxX;
	fMaxY = maxY;
	fButtonCount = buttonCount;
}


bool
TouchpadContactTracker::PopPendingMovement(touchpad_movement* movement)
{
	if (fHasQueuedMovement) {
		// The frame after the pad was reported untouched for a change
		// of the finger the position follows.
		fHasQueuedMovement = false;
		*movement = fQueuedMovement;
		fLastMovement = *movement;
		return true;
	}

	return false;
}


/*!	Puts the contacts of the complete frame into their slots by contact ID: a
	contact that was on the pad already keeps its slot. Returns the number of
	contacts.
*/
int
TouchpadContactTracker::AssignSlotsByID(const touchpad_contact* frame,
	uint32 frameCount)
{
	touchpad_contact contacts[HID_TOUCHPAD_MAX_CONTACTS];
	uint32 mask = 0;
	bool placed[HID_TOUCHPAD_MAX_CONTACTS];
	memset(placed, 0, sizeof(placed));

	if (frameCount > HID_TOUCHPAD_MAX_CONTACTS)
		frameCount = HID_TOUCHPAD_MAX_CONTACTS;

	for (uint32 i = 0; i < frameCount; i++) {
		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((fLastFingerMask & (1u << slot)) == 0
				|| (mask & (1u << slot)) != 0
				|| fLastContacts[slot].id != frame[i].id) {
				continue;
			}
			contacts[slot] = frame[i];
			mask |= 1u << slot;
			placed[i] = true;
			break;
		}
	}

	// A new contact takes a slot that was free in the last frame too, so it
	// is not taken for the one that just left it.
	for (uint32 i = 0; i < frameCount; i++) {
		if (placed[i])
			continue;
		int freeSlot = -1;
		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((mask & (1u << slot)) != 0)
				continue;
			if ((fLastFingerMask & (1u << slot)) == 0) {
				freeSlot = slot;
				break;
			}
			if (freeSlot < 0)
				freeSlot = slot;
		}
		if (freeSlot < 0)
			break;
		contacts[freeSlot] = frame[i];
		mask |= 1u << freeSlot;
	}

	fFingerMask = mask;
	int count = 0;
	for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
		if ((mask & (1u << slot)) != 0) {
			fContacts[slot] = contacts[slot];
			count++;
		}
	}

	return count;
}


/*!	Assigns contacts of the current frame to persistent slots using greedy
	nearest-neighbor matching against the previous frame's active slots, for
	hardware that does not report stable contact IDs.
*/
int
TouchpadContactTracker::AssignSlotsByProximity(const touchpad_contact* frame,
	uint32 frameCount)
{
	touchpad_contact contacts[HID_TOUCHPAD_MAX_CONTACTS];
	uint32 mask = 0;
	bool placed[HID_TOUCHPAD_MAX_CONTACTS];
	bool slotUsed[HID_TOUCHPAD_MAX_CONTACTS];
	memset(placed, 0, sizeof(placed));
	memset(slotUsed, 0, sizeof(slotUsed));

	if (frameCount > HID_TOUCHPAD_MAX_CONTACTS)
		frameCount = HID_TOUCHPAD_MAX_CONTACTS;

	// Reject matches farther than a quarter of the pad span in a single frame
	// so lifting one finger while another lands elsewhere starts a fresh slot
	// instead of inheriting the old slot and jumping the pointer.
	int64 maxStep = (int64)max_c(fMaxX, fMaxY) / 4;
	int64 maxDistSq = maxStep > 0 ? maxStep * maxStep : 0;

	// Match existing active slots to the nearest incoming contact.
	for (uint32 match = 0; match < frameCount; match++) {
		int bestSlot = -1;
		int bestIdx = -1;
		int64 bestDist = maxDistSq > 0 ? maxDistSq + 1 : INT64_MAX;

		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((fLastFingerMask & (1u << slot)) == 0 || slotUsed[slot])
				continue;

			for (uint32 i = 0; i < frameCount; i++) {
				if (placed[i])
					continue;
				int64 dx = (int64)frame[i].x - (int64)fLastContacts[slot].x;
				int64 dy = (int64)frame[i].y - (int64)fLastContacts[slot].y;
				int64 dist = dx * dx + dy * dy;
				if (dist < bestDist) {
					bestDist = dist;
					bestSlot = slot;
					bestIdx = (int)i;
				}
			}
		}

		if (bestSlot < 0 || bestIdx < 0)
			break;

		contacts[bestSlot] = frame[bestIdx];
		mask |= 1u << bestSlot;
		slotUsed[bestSlot] = true;
		placed[bestIdx] = true;
	}

	// Place remaining new contacts into free slots, preferring slots that were
	// unused in the previous frame.
	for (uint32 i = 0; i < frameCount; i++) {
		if (placed[i])
			continue;
		int freeSlot = -1;
		for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
			if ((mask & (1u << slot)) != 0)
				continue;
			if ((fLastFingerMask & (1u << slot)) == 0) {
				freeSlot = slot;
				break;
			}
			if (freeSlot < 0)
				freeSlot = slot;
		}
		if (freeSlot < 0)
			break;

		contacts[freeSlot] = frame[i];
		mask |= 1u << freeSlot;
	}

	fFingerMask = mask;
	int count = 0;
	for (int slot = 0; slot < HID_TOUCHPAD_MAX_CONTACTS; slot++) {
		if ((mask & (1u << slot)) != 0) {
			fContacts[slot] = contacts[slot];
			count++;
		}
	}

	return count;
}


bool
TouchpadContactTracker::ProcessFrame(int count, uint32 buttons,
	touchpad_movement* movement, bool* _immediate)
{
	if (_immediate != NULL)
		*_immediate = false;

	memset(movement, 0, sizeof(*movement));
	movement->buttons = buttons;
	_TrackPosition(movement, count);
	if (!_EmulateButtons(movement, count))
		return false;

	if (fReanchor) {
		fReanchor = false;
		if (movement->buttons != 0) {
			fQueuedMovement = *movement;
			fHasQueuedMovement = true;
			uint8 heldButtons = movement->buttons;
			uint8 heldFingers = movement->fingers;
			uint8 heldWidth = movement->fingerWidth;
			memset(movement, 0, sizeof(*movement));
			movement->buttons = heldButtons;
			movement->fingers = heldFingers;
			movement->fingerWidth = heldWidth;
			fLastMovement = *movement;
			if (_immediate != NULL)
				*_immediate = true;
			return true;
		}
	}

	// A touchpad sends reports at its scan rate while a finger rests on it.
	// movement_maker takes an unchanged position for the end of a movement and
	// drops what it has gathered of it, which loses slow movements; only pass
	// on changes.
	if (memcmp(movement, &fLastMovement, sizeof(*movement)) == 0)
		return false;

	return true;
}


void
TouchpadContactTracker::CommitMovement(const touchpad_movement& movement)
{
	fLastMovement = movement;
}


/*!	Reports one position for all contacts, as i2c_elan does: it follows the
	contacts that were down in the last frame too. Averaging them instead
	would make the position jump whenever a finger is added or lifted, as at
	the end of every two finger scroll, and movement_maker would move the
	cursor by that much.
*/
void
TouchpadContactTracker::_TrackPosition(touchpad_movement* movement, int count)
{
	uint32 common = fFingerMask & fLastFingerMask;
	uint32 sumX = 0, sumY = 0;
	int32 deltaX = 0, deltaY = 0, moved = -1;
	int32 moves[HID_TOUCHPAD_MAX_CONTACTS];
	memset(moves, 0, sizeof(moves));
	int followed = -1;
	for (int i = 0; i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1u << i)) == 0)
			continue;
		sumX += fContacts[i].x;
		sumY += fContacts[i].y;

		if ((common & (1u << i)) == 0)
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
		// finger, ProcessFrame() first reports the pad as untouched with
		// the button still down: movement_maker then starts a new movement
		// from there, and the pointer does not jump.
		int anchor = fAnchor;
		if (anchor < 0 || (fFingerMask & (1u << anchor)) == 0) {
			anchor = followed;
			for (int i = 0; anchor < 0 && i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
				if ((fFingerMask & (1u << i)) != 0)
					anchor = i;
			}
		} else if (followed >= 0 && followed != anchor
			&& moves[followed] >= moves[anchor] + kAnchorSwitchMovement) {
			anchor = followed;
		}
		int32 x = (int32)fContacts[anchor].x;
		int32 y = (int32)fContacts[anchor].y;
		if (anchor != fAnchor && fLastFingerMask != 0
			&& abs(x - fPositionX) + abs(y - fPositionY) > 2) {
			fReanchor = true;
		}
		fAnchor = anchor;
		fPositionX = x;
		fPositionY = y;
	} else if (count > 0 && fLastFingerMask == 0) {
		fAnchor = -1;
		fPositionX = (int32)(sumX / (uint32)count);
		fPositionY = (int32)(sumY / (uint32)count);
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

		fPositionX = min_c(max_c(fPositionX, (int32)0), (int32)fMaxX);
		fPositionY = min_c(max_c(fPositionY, (int32)0), (int32)fMaxY);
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
	movement->xPosition = (uint32)max_c(fPositionX, (int32)1);
	movement->yPosition = (uint32)fPositionY;
	movement->zPressure = fContactPressure;
	// movement_maker follows the Synaptics width scale: 4 to 7 is a finger,
	// 8 and up a palm, 0 and 1 mean two and three fingers. Palms are already
	// left out by the caller.
	if (count == 1)
		movement->fingerWidth = 5;
	else
		movement->fingerWidth = count == 2 ? 0 : 1;
}


/*!	Counts the fingers of a click. A thumb pressing the bottom of the pad
	while another finger rests well above it (separated by at least 1/4 of the
	pad height) is a one finger click, so that a thumb can click and the other
	finger drag. Adjacent two-finger clicks near the bottom edge stay two
	fingers so right-clicking works reliably across the whole pad.
*/
int
TouchpadContactTracker::_ClickFingers(int count,
	const touchpad_contact** presser) const
{
	const touchpad_contact* lowest = NULL;
	int low = 0;
	uint32 minY = 0xffffffffu;
	uint32 maxY = 0;
	for (int i = 0; i < HID_TOUCHPAD_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1u << i)) == 0)
			continue;
		if (lowest == NULL || fContacts[i].y < lowest->y)
			lowest = &fContacts[i];
		if (fContacts[i].y < fMaxY / 5)
			low++;
		if (fContacts[i].y < minY)
			minY = fContacts[i].y;
		if (fContacts[i].y > maxY)
			maxY = fContacts[i].y;
	}

	*presser = lowest;
	if (count == 2 && low == 1 && maxY > minY + fMaxY / 4)
		return 1;
	return count;
}


/*!	Handles single-finger bottom-right corner right-click (so default Input
	settings keep right-click working on clickpads) and masks a resting
	bottom-edge thumb during clickpad press/drag, while leaving multi-finger
	click and tap button policies to userspace (movement_maker).
*/
bool
TouchpadContactTracker::_EmulateButtons(touchpad_movement* movement, int count)
{
	if (count == 0 && movement->buttons == 0) {
		_ResetContact();
		return true;
	}

	if (fButtonCount <= 1 && (movement->buttons & TOUCHPAD_BUTTON_LEFT) != 0) {
		if (!fContactClicked) {
			fContactClicked = true;
			const touchpad_contact* presser = NULL;
			int fingers = _ClickFingers(count, &presser);
			// A single finger pressing the bottom-right corner maps to right
			// button (latched until release) so default settings work on both
			// i2c_hid PTP and Wellspring clickpads. A thumb at the bottom with
			// an index finger higher up (count == 2, fingers == 1) stays left
			// button and masks extra fingers for click-and-drag.
			if (count == 1 && presser != NULL && presser->y < fMaxY / 5
				&& presser->x > fMaxX / 2) {
				fClickButton = TOUCHPAD_BUTTON_RIGHT;
			} else {
				fClickButton = TOUCHPAD_BUTTON_LEFT;
			}
			fMaskExtraFingers = fingers <= 1;
		}
		movement->buttons
			= (movement->buttons & ~TOUCHPAD_BUTTON_LEFT) | fClickButton;
		if (fMaskExtraFingers && count >= 2) {
			movement->fingers &= -movement->fingers;
			movement->fingerWidth = 5;
		}
	} else {
		fClickButton = 0;
		fContactClicked = false;
		fMaskExtraFingers = false;
	}

	return true;
}


void
TouchpadContactTracker::_ResetContact()
{
	fClickButton = 0;
	fContactClicked = false;
	fMaskExtraFingers = false;
}
