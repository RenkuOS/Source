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
*/


#include <errno.h>
#include <stdio.h>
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

	// 3. Crisp 1-finger tap emits down then schedules 10 ms release (not 200 ms).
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

		// Lift finger
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool tappedDown = (res.buttons == 1 && timeout <= 15000);

		// Next tick emits crisp button release
		tm.EventToMovement(&ev, &res, timeout);
		bool tappedUp = (res.buttons == 0 && timeout == B_INFINITE_TIMEOUT);

		report(tappedDown && tappedUp,
			"crisp tap emits immediate press and 10ms release", "");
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

		// Final finger lifts -> right-click down
		memset(&ev, 0, sizeof(ev));
		ev.fingerWidth = 4;
		tm.EventToMovement(&ev, &res, timeout);
		bool rightDown = (res.buttons == 2 && timeout <= 15000);

		// Crisp release
		tm.EventToMovement(&ev, &res, timeout);
		bool rightUp = (res.buttons == 0);

		report(noStrayScroll && noTwitch && rightDown && rightUp,
			"2-finger tap with settle wobble and staggered lift right-clicks",
			"");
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
	test_short_mouse_map();
	test_method_lock();

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILURES");
	return sFailures == 0 ? 0 : 1;
}
