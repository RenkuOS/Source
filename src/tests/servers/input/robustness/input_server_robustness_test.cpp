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


int
main()
{
	test_touchpad_area("touchpad area of width 0", 100, 100);
	test_touchpad_area("touchpad area of width 5000", 0, 5000);
	test_touchpad_area("touchpad area of width 40000", 0, 40000);
	test_short_mouse_map();
	test_method_lock();

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILURES");
	return sFailures == 0 ? 0 : 1;
}
