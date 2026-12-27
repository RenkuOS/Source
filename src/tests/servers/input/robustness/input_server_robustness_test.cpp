/*
 * Copyright 2026, Akakor, 197073812+12akakor@users.noreply.github.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks input_server against input it must survive:

	- touchpad areas that are empty or wider than the Synaptics pad the
	  speed is calibrated on: MovementMaker::SetSpecs() divided by zero.
	  These run in a child process with this test's own copy of
	  movement_maker.cpp, so a crash is reported instead of ending the test.
	- IS_SET_MOUSE_MAP with a "mousemap" shorter than a mouse_map: the
	  running input_server read past the message data and applied it.
	- Alt+Space with no other input method: SetNextMethod() kept the input
	  method list lock, so the next IS_SET_METHOD hung the input_server
	  looper. Press Alt+Space once before running this test to check it;
	  if it fails, input_server no longer answers and you have to reboot.
	- high-rate shallow diagonal touchpad motion (sub-pixel remainder on the
	  slower axis must survive alternating zero-delta packets) and long
	  vertical drags with rare +1 X creep (axis remainder must reset after
	  consecutive idle packets to avoid sideways drift).
	- touchpad clickpad stabilization, latched multi-finger click identity,
	  crisp 10 ms tap release, and two-finger tap with settle wobble and
	  staggered lift-off.
	- inertial two-finger scrolling (flick launch, coasting, immediate stop
	  on touch), three-finger drag, and four-finger workspace swipe.
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <InterfaceDefs.h>
#include <Messenger.h>

#include <InputServerTypes.h>

#include "movement_maker.h"


static const char* kInputServer = "application/x-vnd.Be-input_server";
static const bigtime_t kReplyTimeout = 3000000;

static int sFailures = 0;


static void
report(bool passed, const char* name, const char* detail)
{
	printf("%s: %s: %s\n", passed ? "PASS" : "FAIL", name, detail);
	if (!passed)
		sFailures++;
}


static void
move_on_area(uint16 start, uint16 end)
{
	touchpad_specs specs = {};
	specs.areaStartX = specs.areaStartY = start;
	specs.areaEndX = specs.areaEndY = end;
	specs.maxPressure = 255;

	TouchpadMovement movement;
	movement.SetSettings(kDefaultTouchpadSettings);
	movement.SetSpecs(specs);

	// a finger that touches and moves, so the area is used as a divisor
	touchpad_movement event = {};
	event.zPressure = 60;
	event.fingers = B_ONE_FINGER;
	event.fingerWidth = 4;
	mouse_movement result;
	bigtime_t repeatTimeout;
	for (uint32 i = 0; i < 4; i++) {
		event.xPosition = start + i * 10;
		event.yPosition = start + i * 10;
		movement.EventToMovement(&event, &result, repeatTimeout);
	}
}


static void
test_touchpad_area(const char* name, uint16 start, uint16 end)
{
	pid_t child = fork();
	if (child == 0) {
		alarm(5);
		move_on_area(start, end);
		_exit(0);
	}
	if (child < 0) {
		report(false, name, strerror(errno));
		return;
	}

	int status;
	waitpid(child, &status, 0);
	char detail[64];
	if (WIFSIGNALED(status)) {
		snprintf(detail, sizeof(detail), "crashed with signal %d",
			WTERMSIG(status));
		report(false, name, detail);
	} else
		report(true, name, "movement computed");
}


static status_t
send(BMessage& message, BMessage& reply)
{
	status_t status = BMessenger(kInputServer).SendMessage(&message, &reply,
		kReplyTimeout, kReplyTimeout);
	if (status != B_OK)
		return status;
	int32 result;
	if (reply.FindInt32("status", &result) != B_OK)
		return B_BAD_REPLY;
	return result;
}


static status_t
get_map(mouse_map& map)
{
	BMessage request(IS_GET_MOUSE_MAP);
	BMessage reply;
	status_t status = send(request, reply);
	if (status != B_OK)
		return status;
	const void* data;
	ssize_t size;
	status = reply.FindData("mousemap", B_RAW_TYPE, &data, &size);
	if (status != B_OK)
		return status;
	if (size != sizeof(mouse_map))
		return B_BAD_DATA;
	memcpy(&map, data, sizeof(map));
	return B_OK;
}


static status_t
set_map(const void* data, ssize_t size)
{
	BMessage request(IS_SET_MOUSE_MAP);
	request.AddData("mousemap", B_RAW_TYPE, data, size);
	BMessage reply;
	return send(request, reply);
}


static void
test_short_mouse_map()
{
	const char* name = "short mouse map";
	mouse_map before;
	status_t status = get_map(before);
	if (status != B_OK) {
		report(false, name, strerror(status));
		return;
	}

	uint32 shortMap = 0;
	status = set_map(&shortMap, sizeof(shortMap));

	mouse_map after;
	bool unchanged = get_map(after) == B_OK
		&& memcmp(&before, &after, sizeof(before)) == 0;
	set_map(&before, sizeof(before));

	char detail[96];
	snprintf(detail, sizeof(detail), "set returned \"%s\", map %s",
		strerror(status), unchanged ? "unchanged" : "changed (restored)");
	report(status == B_BAD_VALUE && unchanged, name, detail);
}


static void
test_method_lock()
{
	// No method has this cookie, so input_server only walks the method
	// list under its lock and answers.
	BMessage request(IS_SET_METHOD);
	request.AddInt32("cookie", -1);
	BMessage reply;
	status_t status = send(request, reply);

	char detail[96];
	if (status == B_TIMED_OUT) {
		snprintf(detail, sizeof(detail),
			"no answer in 3 s, the input method list lock is held");
	} else {
		snprintf(detail, sizeof(detail), "answered: %s", strerror(status));
	}
	report(status == B_OK, "input method list after Alt+Space", detail);
}


static void
test_high_rate_diagonal_motion()
{
	touchpad_specs specs;
	memset(&specs, 0, sizeof(specs));
	specs.areaStartX = 0;
	specs.areaEndX = 4100;
	specs.areaStartY = 0;
	specs.areaEndY = 3140;
	specs.realMaxPressure = 50;
	specs.maxPressure = 255;

	TouchpadMovement movement;
	movement.SetSettings(kDefaultTouchpadSettings);
	movement.SetSpecs(specs);

	// High-rate shallow diagonal swipe: X advances by 18 each packet (leaving
	// a sub-pixel remainder) while Y advances by 5 every other packet (so
	// diffY is 0 on alternating packets). Before preserving remainders and
	// keeping fDeltaSum across single-axis pauses, totalY stayed 0 and ~33%
	// of totalX was dropped.
	touchpad_movement event;
	memset(&event, 0, sizeof(event));
	event.zPressure = 60;
	event.fingers = B_ONE_FINGER;
	event.fingerWidth = 5;

	int32 totalX = 0;
	int32 totalY = 0;
	uint32 x = 1000;
	uint32 y = 1000;
	for (uint32 i = 0; i < 60; i++) {
		x += 18;
		if ((i & 1) == 0)
			y += 5;
		event.xPosition = x;
		event.yPosition = y;
		mouse_movement result;
		bigtime_t repeatTimeout = B_INFINITE_TIMEOUT;
		if (movement.EventToMovement(&event, &result, repeatTimeout) == B_OK) {
			totalX += result.xdelta;
			totalY += result.ydelta;
		}
	}

	char detail[96];
	snprintf(detail, sizeof(detail), "totalX=%" B_PRId32 ", totalY=%" B_PRId32,
		totalX, totalY);
	report(totalX >= 75 && totalY >= 8,
		"high-rate diagonal motion preserves sub-pixel remainder", detail);

	// Long vertical drag with occasional +1 X creep every 6 packets should
	// reset fDeltaSumX after idle packets instead of drifting sideways.
	TouchpadMovement vertical;
	vertical.SetSettings(kDefaultTouchpadSettings);
	vertical.SetSpecs(specs);
	int32 driftX = 0;
	int32 moveY = 0;
	x = 1000;
	y = 1000;
	for (uint32 i = 0; i < 120; i++) {
		y += 18;
		if ((i % 6) == 0)
			x += 1;
		event.xPosition = x;
		event.yPosition = y;
		mouse_movement result;
		bigtime_t repeatTimeout = B_INFINITE_TIMEOUT;
		if (vertical.EventToMovement(&event, &result, repeatTimeout) == B_OK) {
			driftX += result.xdelta;
			moveY += result.ydelta;
		}
	}
	snprintf(detail, sizeof(detail), "driftX=%" B_PRId32 ", moveY=%" B_PRId32,
		driftX, moveY);
	report(driftX == 0 && moveY > 100,
		"long vertical drag with rare +1 X creep does not drift sideways",
		detail);
}


static void
test_touchpad_click_and_tap()
{
	touchpad_specs specs;
	memset(&specs, 0, sizeof(specs));
	specs.areaStartX = 0;
	specs.areaEndX = 4100;
	specs.areaStartY = 0;
	specs.areaEndY = 2812;
	specs.realMaxPressure = 50;
	specs.maxPressure = 255;

	touchpad_settings settings = kDefaultTouchpadSettings;
	settings.scroll_rightrange = 0.0f;
	settings.scroll_bottomrange = 0.0f;
	settings.finger_click = true;
	settings.software_button_areas = false;
	settings.scroll_twofinger = true;
	settings.scroll_twofinger_horizontal = true;
	settings.scroll_twofinger_natural_scrolling = true;

	// 1. Click stabilization absorbs tiny finger-roll jitter right on press,
	//    while larger deliberate motion breaks out cleanly into a drag.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		tm.EventToMovement(&ev, &res, timeout);

		// Press clickpad with a tiny 20-unit fingertip roll (~1-2 px)
		ev.buttons = 1;
		ev.xPosition = 2020;
		ev.yPosition = 1415;
		tm.EventToMovement(&ev, &res, timeout);
		report(res.buttons == 1 && res.xdelta == 0 && res.ydelta == 0,
			"click stabilization suppresses small press jitter", "");

		// Large drag breaks through stabilization immediately
		ev.xPosition = 2200;
		ev.yPosition = 1415;
		tm.EventToMovement(&ev, &res, timeout);
		report(res.buttons == 1 && res.xdelta > 5,
			"deliberate drag breaks out of click stabilization", "");
	}

	// 2. Latched 2-finger click stays right-button even if one finger lifts
	//    slightly before the physical switch releases.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.buttons = 1;
		ev.xPosition = 2000;
		ev.yPosition = 1400;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		tm.EventToMovement(&ev, &res, timeout);
		bool pressedRight = (res.buttons == 2);

		// Lift one finger while switch is still pressed
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		tm.EventToMovement(&ev, &res, timeout);
		bool stayedRight = (res.buttons == 2);

		report(pressedRight && stayedRight,
			"latched 2-finger click stays right-button while held", "");
	}

	// 3. 1-finger tap-and-drag stays active when touching again within the
	//    tap window and releases once the drag finishes.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		tm.EventToMovement(&ev, &res, timeout);

		// Lift finger -> tap click down, tap-drag armed
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool tappedDown = (res.buttons == 1 && timeout == 50000);

		// Touch down again immediately and drag -> button stays held
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);
		bool dragHeld1 = (res.buttons == 1);

		ev.xPosition = 2300;
		tm.EventToMovement(&ev, &res, timeout);
		bool dragMoved = (res.buttons == 1 && res.xdelta > 5);

		report(tappedDown && dragHeld1 && dragMoved,
			"1-finger tap-and-drag holds button while dragging", "");
	}

	// 4. Two-finger tap with minor settle wobble and staggered 1-finger lift
	//    must still emit right-click with zero stray scroll or cursor twitch.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1400;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		tm.EventToMovement(&ev, &res, timeout);

		// Slight 25-unit finger settle wobble (below 40-unit scroll deadzone)
		ev.xPosition = 2010;
		ev.yPosition = 1425;
		tm.EventToMovement(&ev, &res, timeout);
		bool noStrayScroll = (res.wheel_xdelta == 0 && res.wheel_ydelta == 0);

		// Staggered lift: 1 finger lifts first while other shifts slightly
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2030;
		ev.yPosition = 1445;
		tm.EventToMovement(&ev, &res, timeout);
		bool noTwitch = (res.xdelta == 0 && res.ydelta == 0);

		// Final finger lifts -> right-click down with crisp 10ms release
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool rightDown = (res.buttons == 2 && timeout <= 15000);

		// Crisp release
		tm.EventToMovement(&ev, &res, timeout);
		bool rightUp = (res.buttons == 0 && timeout == B_INFINITE_TIMEOUT);

		report(noStrayScroll && noTwitch && rightDown && rightUp,
			"2-finger tap with settle wobble and staggered lift right-clicks",
			"");
	}

	// 5. Pending tap release never drops a real touch report and always
	//    releases before a physical button press so _UpdateButtons sees 0->1.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;

		// 2-finger tap -> right button down, pending release
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool tapDown = (res.buttons == 2 && timeout <= 15000);

		// Real touch arrives immediately before release timeout: must release
		// AND start tracking movement (not drop the touch report)
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);
		bool releasedOnTouch = (res.buttons == 0);

		ev.xPosition = 2200;
		tm.EventToMovement(&ev, &res, timeout);
		bool movedAfterTouch = (res.buttons == 0 && res.xdelta > 5);

		// Lift, then 2-finger tap followed immediately by physical 2-finger click
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);

		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool tap2Down = (res.buttons == 2);

		// Physical 2-finger press while release is pending -> emits release
		// with timeout == 0, then immediate replay emits fresh button down
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.buttons = 1;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);
		bool flushedRelease = (res.buttons == 0 && timeout == 0);

		tm.EventToMovement(&ev, &res, timeout);
		bool physicalDown = (res.buttons == 2 && res.clicks >= 2);

		report(tapDown && releasedOnTouch && movedAfterTouch && tap2Down
			&& flushedRelease && physicalDown,
			"pending tap release preserves touches and physical clicks", "");
	}

	// 6. A deliberate 1-finger swipe right after a 2-finger touch within the
	//    250ms tap window moves the cursor and does not fire a right-click.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;

		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		// Lift 1 finger, then swipe remaining finger well past 15px threshold
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		bool cursorMoved = false;
		for (int i = 1; i <= 8; i++) {
			ev.xPosition = 2000 + i * 80;
			tm.EventToMovement(&ev, &res, timeout);
			if (res.xdelta > 0)
				cursorMoved = true;
		}

		// Lift final finger -> must NOT fire spurious right-click
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool noSpuriousRightClick = (res.buttons == 0);

		report(cursorMoved && noSpuriousRightClick,
			"1-finger swipe after 2-finger touch moves cursor without right-click",
			"");
	}

	// 7. Discrete physical button chords (L -> L+R -> R -> release) must
	//    never be swallowed by clickpad latching.
	{
		TouchpadMovement tm;
		touchpad_settings discreteSettings = settings;
		discreteSettings.software_button_areas = false;
		tm.SetSettings(discreteSettings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;

		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		ev.buttons = 1;
		tm.EventToMovement(&ev, &res, timeout);
		bool leftOnly = (res.buttons == 1);

		ev.buttons = 3;
		tm.EventToMovement(&ev, &res, timeout);
		bool leftAndRight = (res.buttons == 3);

		ev.buttons = 2;
		tm.EventToMovement(&ev, &res, timeout);
		bool rightOnly = (res.buttons == 2);

		ev.buttons = 0;
		tm.EventToMovement(&ev, &res, timeout);
		bool releasedAll = (res.buttons == 0);

		report(leftOnly && leftAndRight && rightOnly && releasedAll,
			"discrete physical button chords L -> L+R -> R preserved", "");
	}

	// 8. Staggered 2-finger breakout flushes held delta without losing it.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);
		tm.click_speed = 500000;

		touchpad_movement ev;
		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;

		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		// Anchor 1-finger tracking, absorb ~12px across 3 held steps (~4px each),
		// then cross the 15px breakout threshold and verify all ~16px flush.
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		tm.EventToMovement(&ev, &res, timeout);

		bool heldStill = true;
		for (int step = 1; step <= 3; step++) {
			ev.xPosition = 2000 + step * 60;
			tm.EventToMovement(&ev, &res, timeout);
			if (res.xdelta != 0)
				heldStill = false;
		}

		ev.xPosition = 2240;
		tm.EventToMovement(&ev, &res, timeout);
		bool flushedHeldPlusNew = (res.xdelta >= 16);

		report(heldStill && flushedHeldPlusNew,
			"staggered 2-finger breakout flushes absorbed delta", "");
	}
}


static void
test_touchpad_inertia_and_gestures()
{
	touchpad_specs specs;
	memset(&specs, 0, sizeof(specs));
	specs.areaStartX = 0;
	specs.areaEndX = 4100;
	specs.areaStartY = 0;
	specs.areaEndY = 2812;
	specs.realMaxPressure = 50;
	specs.maxPressure = 255;

	touchpad_settings settings = kDefaultTouchpadSettings;
	settings.scroll_rightrange = 0.0f;
	settings.scroll_bottomrange = 0.0f;
	settings.finger_click = true;
	settings.software_button_areas = false;
	settings.scroll_twofinger = true;
	settings.scroll_twofinger_horizontal = true;
	settings.scroll_twofinger_natural_scrolling = true;

	// 1. Two-finger flick launches inertial scroll and touch stops it dead.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x03;
		ev.fingerWidth = 0;
		ev.xPosition = 2000;
		ev.yPosition = 1000;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		for (int i = 0; i < 8; i++) {
			ev.yPosition = 1000 + i * 160;
			tm.EventToMovement(&ev, &res, timeout);
			snooze(8000);
		}

		// Lift fingers to trigger inertial coasting
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool launched = (timeout > 0 && timeout <= 20000);

		int32 coastSteps = 0;
		for (int j = 0; j < 6; j++) {
			snooze(16000);
			tm.EventToMovement(&ev, &res, timeout);
			coastSteps += abs(res.wheel_ydelta);
		}

		// Touching down cancels inertia immediately
		ev.zPressure = 40;
		ev.fingers = 0x01;
		ev.fingerWidth = 5;
		ev.xPosition = 2000;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);
		bool stoppedOnTouch = (res.wheel_ydelta == 0
			&& timeout == B_INFINITE_TIMEOUT);

		report(launched && coastSteps > 0 && stoppedOnTouch,
			"inertial 2-finger scroll coasts on flick and stops on touch", "");
	}

	// 2. Three-finger slide enters 3-finger drag (left button held) and releases
	//    on lift, while 4-finger horizontal swipe triggers workspace switch.
	{
		TouchpadMovement tm;
		tm.SetSettings(settings);
		tm.SetSpecs(specs);

		touchpad_movement ev;
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x07;
		ev.fingerWidth = 1;
		ev.xPosition = 1500;
		ev.yPosition = 1400;

		mouse_movement res;
		bigtime_t timeout = B_INFINITE_TIMEOUT;
		tm.EventToMovement(&ev, &res, timeout);

		bool dragged = false;
		for (int i = 1; i <= 10; i++) {
			ev.xPosition = 1500 + i * 40;
			tm.EventToMovement(&ev, &res, timeout);
			if (res.buttons == 1 && res.xdelta > 0)
				dragged = true;
		}
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool released = (res.buttons == 0);
		report(dragged && released,
			"3-finger slide performs left-button drag and releases on lift", "");

		// 4-finger horizontal swipe
		memset(&ev, 0, sizeof(ev));
		ev.zPressure = 40;
		ev.fingers = 0x0f;
		ev.fingerWidth = 1;
		ev.xPosition = 2500;
		ev.yPosition = 1400;
		tm.EventToMovement(&ev, &res, timeout);

		ev.xPosition = 2000;
		tm.EventToMovement(&ev, &res, timeout);
		int32 sx = 0, sy = 0;
		bool swiped = tm.ConsumeWorkspaceSwipe(sx, sy);
		report(swiped && sx == 1 && sy == 0 && res.buttons == 0,
			"4-finger swipe left triggers next workspace once", "");
	}
}


int
main()
{
	test_touchpad_area("touchpad area of width 0", 100, 100);
	test_touchpad_area("touchpad area of width 5000", 0, 5000);
	test_touchpad_area("touchpad area of width 40000", 0, 40000);
	test_high_rate_diagonal_motion();
	test_touchpad_click_and_tap();
	test_touchpad_inertia_and_gestures();
	test_short_mouse_map();
	test_method_lock();

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILURES");
	return sFailures == 0 ? 0 : 1;
}
