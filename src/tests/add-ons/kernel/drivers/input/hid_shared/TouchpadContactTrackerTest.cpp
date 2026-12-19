/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Tests for TouchpadContactTracker clickpad contact masking and pass-through.

	Build and run (on Haiku, from the top of the source tree):
		S=src/add-ons/kernel/drivers/input/hid_shared
		T=src/tests/add-ons/kernel/drivers/input/hid_shared
		g++ -std=gnu++17 -I $S -I headers/private/input \
			$S/TouchpadContactTracker.cpp $T/TouchpadContactTrackerTest.cpp \
			-o TouchpadContactTrackerTest
		./TouchpadContactTrackerTest
*/


#include "TouchpadContactTracker.h"

#include <stdio.h>
#include <stdlib.h>


static int sPassed = 0;
static int sFailed = 0;


static int
popcount(uint8 mask)
{
	int count = 0;
	for (; mask != 0; mask >>= 1) {
		if ((mask & 1) != 0)
			count++;
	}
	return count;
}


static void
check(bool condition, const char* name)
{
	if (condition) {
		printf("PASS: %s\n", name);
		sPassed++;
	} else {
		fprintf(stderr, "FAIL: %s\n", name);
		sFailed++;
	}
}


static void
test_bottom_right_single_finger_click_is_right()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	touchpad_contact frame[1] = { { 1, 3500, 200 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(frame, 1);
	check(tracker.ProcessFrame(count, 0, &mov), "bottom-right hover emits");
	tracker.CommitMovement(mov);

	// Press clickpad with 1 finger in bottom-right: maps to RIGHT button so
	// clickpad right-clicking works with default Input settings
	count = tracker.AssignSlotsByProximity(frame, 1);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"bottom-right 1-finger press emits");
	check(mov.buttons == TOUCHPAD_BUTTON_RIGHT,
		"bottom-right 1-finger click maps to TOUCHPAD_BUTTON_RIGHT");
	check(mov.xPosition == 3500 && mov.yPosition == 200,
		"bottom-right 1-finger click preserves coordinates");
	tracker.CommitMovement(mov);

	// Sliding out of corner while switch stays held keeps RIGHT latched
	touchpad_contact dragged[1] = { { 1, 1000, 1500 } };
	count = tracker.AssignSlotsByProximity(dragged, 1);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"bottom-right 1-finger held drag emits");
	check(mov.buttons == TOUCHPAD_BUTTON_RIGHT,
		"bottom-right 1-finger click keeps RIGHT latched while held");
	tracker.CommitMovement(mov);

	count = tracker.AssignSlotsByProximity(dragged, 1);
	check(tracker.ProcessFrame(count, 0, &mov),
		"bottom-right 1-finger release emits");
	check(mov.buttons == 0, "bottom-right 1-finger release clears buttons");
	tracker.CommitMovement(mov);

	// Single finger press in bottom-left stays LEFT
	touchpad_contact leftCorner[1] = { { 1, 600, 200 } };
	count = tracker.AssignSlotsByProximity(leftCorner, 1);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"bottom-left 1-finger press emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT,
		"bottom-left 1-finger click stays TOUCHPAD_BUTTON_LEFT");
	tracker.CommitMovement(mov);
}


static void
test_thumb_bottom_right_with_index_drag_masks_to_one_finger()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	// Index finger in upper middle + thumb pressing bottom-right
	touchpad_contact frame[2] = { { 1, 2000, 1800 }, { 2, 3400, 250 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(frame, 2);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"index + bottom-right thumb click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT,
		"index + bottom-right thumb click stays TOUCHPAD_BUTTON_LEFT");
	check(popcount(mov.fingers) == 1 && mov.fingerWidth == 5,
		"index + resting bottom thumb masks to 1 finger for drag");
	tracker.CommitMovement(mov);
}


static void
test_multi_finger_clicks_preserve_finger_count_for_userspace()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	// Hover with 2 fingers first, then press clickpad: triggers re-anchor from
	// midpoint to anchor finger. BOTH the re-anchor frame and the queued frame
	// must preserve 2 fingers so movement_maker latches a right-click!
	touchpad_contact two[2] = { { 1, 1500, 1400 }, { 2, 2200, 1450 } };
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(two, 2);
	check(tracker.ProcessFrame(count, 0, &mov), "2-finger hover emits");
	tracker.CommitMovement(mov);

	count = tracker.AssignSlotsByProximity(two, 2);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"2-finger click after hover emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT && popcount(mov.fingers) == 2,
		"2-finger re-anchor frame preserves 2 fingers for userspace");
	tracker.CommitMovement(mov);

	if (tracker.PopPendingMovement(&mov)) {
		check(mov.buttons == TOUCHPAD_BUTTON_LEFT && popcount(mov.fingers) == 2,
			"2-finger queued frame preserves 2 fingers for userspace");
	}

	// Release all fingers
	count = tracker.AssignSlotsByProximity(NULL, 0);
	tracker.ProcessFrame(count, 0, &mov);
	tracker.CommitMovement(mov);

	// Adjacent 2-finger click near bottom edge (index below 20%, middle just
	// above 20%, vertical gap < 25%) must NOT be masked to 1 finger.
	touchpad_contact twoLow[2] = { { 1, 1800, 420 }, { 2, 2100, 650 } };
	count = tracker.AssignSlotsByProximity(twoLow, 2);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"adjacent bottom-area 2-finger click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT && popcount(mov.fingers) == 2,
		"adjacent bottom-area 2-finger click preserves 2 fingers");
	tracker.CommitMovement(mov);

	count = tracker.AssignSlotsByProximity(NULL, 0);
	tracker.ProcessFrame(count, 0, &mov);
	tracker.CommitMovement(mov);

	// Three fingers -> preserves 3 fingers for movement_maker
	touchpad_contact three[3]
		= { { 1, 1200, 1400 }, { 2, 2000, 1450 }, { 3, 2800, 1400 } };
	count = tracker.AssignSlotsByProximity(three, 3);
	check(tracker.ProcessFrame(count, TOUCHPAD_BUTTON_LEFT, &mov),
		"3-finger click emits");
	check(mov.buttons == TOUCHPAD_BUTTON_LEFT && popcount(mov.fingers) == 3,
		"3-finger click passes 3 fingers to userspace finger_click");
	tracker.CommitMovement(mov);
}


static void
test_four_finger_contacts_reported_in_mask()
{
	TouchpadContactTracker tracker;
	tracker.SetGeometry(4100, 2812, 1);

	touchpad_contact four[4] = {
		{ 1, 800, 1400 }, { 2, 1600, 1450 },
		{ 3, 2400, 1450 }, { 4, 3200, 1400 }
	};
	touchpad_movement mov;

	int count = tracker.AssignSlotsByProximity(four, 4);
	check(tracker.ProcessFrame(count, 0, &mov), "4-finger touch emits");
	check(popcount(mov.fingers) == 4,
		"4-finger touch sets 4 bits in fingers mask");
	tracker.CommitMovement(mov);

	// Lifting does NOT synthesize a kernel right-click tap (handled in userspace)
	count = tracker.AssignSlotsByProximity(NULL, 0);
	tracker.ProcessFrame(count, 0, &mov);
	check(mov.buttons == 0,
		"multi-finger lift does not synthesize duplicate kernel tap button");
}


int
main()
{
	test_bottom_right_single_finger_click_is_right();
	test_thumb_bottom_right_with_index_drag_masks_to_one_finger();
	test_multi_finger_clicks_preserve_finger_count_for_userspace();
	test_four_finger_contacts_reported_in_mask();

	printf("\nTouchpadContactTrackerTest: %d passed, %d failed\n",
		sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
