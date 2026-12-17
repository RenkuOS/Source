/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Tests input_server's touchpad movement maker (movement_maker.cpp) and
	the HID touchpad unit helpers (hid_shared/TouchpadUnits.h):

	- a PS/2 pad still moves the pointer exactly as before: the totals are
	  those of the old code,
	- on a pad without pressure, the tap sensitivity sets the longest touch
	  that is still a tap, instead of being either "always" or "off",
	- the conversion of HID tip pressure.

	The tap tests snooze for the length of a touch, so they take about two
	seconds.

	Build and run on Haiku: jam -q touchpad_movement_test, then run it.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>

#include <OS.h>

#include "movement_maker.h"
#include "TouchpadUnits.h"


static int sFailures = 0;


static void
check(bool passed, const char* name, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: %s: ", passed ? "PASS" : "FAIL", name);
	vprintf(format, args);
	printf("\n");
	va_end(args);
	if (!passed)
		sFailures++;
}


/*!	TouchpadMovement does not initialize all of its state; input_server
	gets it zeroed in practice. Give each test a zeroed one too, so that the
	results do not depend on what was on the heap.
*/
class TestPad {
public:
	TestPad(const touchpad_specs& specs, uint8 tapSensibility)
	{
		fStorage = calloc(1, sizeof(TouchpadMovement));
		fMovement = new(fStorage) TouchpadMovement;
		fMovement->click_speed = 500000;

		touchpad_settings settings = kDefaultTouchpadSettings;
		settings.tapgesture_sensibility = tapSensibility;
		fMovement->SetSettings(settings);
		fMovement->SetSpecs(specs);
	}

	~TestPad()
	{
		fMovement->~TouchpadMovement();
		free(fStorage);
	}

	mouse_movement Touch(uint32 x, uint32 y, uint8 pressure = 40)
	{
		touchpad_movement event = {};
		event.xPosition = x;
		event.yPosition = y;
		event.zPressure = pressure;
		event.fingers = B_ONE_FINGER;
		event.fingerWidth = 5;
		return _Send(event);
	}

	mouse_movement Lift()
	{
		touchpad_movement event = {};
		event.fingerWidth = 4;
		return _Send(event);
	}

private:
	mouse_movement _Send(const touchpad_movement& event)
	{
		mouse_movement result;
		bigtime_t repeatTimeout;
		fMovement->EventToMovement(&event, &result, repeatTimeout);
		return result;
	}

	void* fStorage;
	TouchpadMovement* fMovement;
};


struct Totals {
	int32 x;
	int32 y;
	int32 events;
};


/*!	Moves a finger in a straight line from (\a x0, \a y0) by \a steps
	reports of (\a dx, \a dy) each, and lifts it. Returns the sum of the
	pointer movements.
*/
static Totals
swipe(TestPad& pad, uint32 x0, uint32 y0, int32 dx, int32 dy, int32 steps)
{
	Totals totals = {};
	for (int32 i = 0; i <= steps; i++) {
		mouse_movement movement = pad.Touch(x0 + i * dx, y0 + i * dy);
		totals.x += movement.xdelta;
		totals.y += movement.ydelta;
		if (movement.xdelta != 0 || movement.ydelta != 0)
			totals.events++;
	}
	pad.Lift();
	return totals;
}


// #pragma mark - PS/2 pads


static touchpad_specs
synaptics_specs()
{
	// as ps2_synaptics.cpp reports them
	touchpad_specs specs = {};
	specs.edgeMotionWidth = 55;
	specs.areaStartX = 1472;
	specs.areaEndX = 5472;
	specs.areaStartY = 1408;
	specs.areaEndY = 4448;
	specs.minPressure = 0;
	specs.realMaxPressure = 50;
	specs.maxPressure = 255;
	return specs;
}


static void
test_legacy_unchanged()
{
	// The totals were measured with movement_maker.cpp of origin/main
	// 91cb9c6f4e.
	struct {
		const char* name;
		int32 dx, dy, steps;
		int32 x, y;
	} kCases[] = {
		{ "slow diagonal", 3, 2, 400, 102, 37 },
		{ "fast diagonal", 60, -40, 40, 172, -118 },
		{ "horizontal", 25, 0, 100, 190, 0 },
	};

	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		TestPad pad(synaptics_specs(), 20);
		Totals totals = swipe(pad, 2000, 3000, kCases[i].dx, kCases[i].dy,
			kCases[i].steps);
		check(totals.x == kCases[i].x && totals.y == kCases[i].y,
			"legacy mapping unchanged", "%s: moved %d, %d, expected %d, %d",
			kCases[i].name, totals.x, totals.y, kCases[i].x, kCases[i].y);
	}
}


static void
test_legacy_tap_unchanged()
{
	// A pad with pressure taps at the default sensitivity on a light touch,
	// and also when the touch lasts up to the tap timeout of 200 ms.
	TestPad pad(synaptics_specs(), 20);
	pad.Touch(3000, 3000, 40);
	snooze(180000);
	mouse_movement up = pad.Lift();
	check(up.buttons == 1, "legacy tap unchanged",
		"180 ms touch with pressure gave buttons 0x%x", up.buttons);
}


// #pragma mark - HID pads


//! A HID touchpad of 3000 x 1800 units, as TouchpadProtocolHandler gives it.
static touchpad_specs
hid_specs()
{
	touchpad_specs specs = {};
	specs.edgeMotionWidth = 3000 * 55 / 4000;
	specs.areaEndX = 3000;
	specs.areaEndY = 1800;
	// no pressure
	specs.minPressure = 0;
	specs.realMaxPressure = 0;
	specs.maxPressure = 255;
	return specs;
}


// #pragma mark - tapping without pressure


static uint32
tap(uint8 sensibility, bigtime_t duration)
{
	TestPad pad(hid_specs(), sensibility);
	pad.Touch(1500, 900);
	snooze(duration);
	mouse_movement up = pad.Lift();
	return up.buttons;
}


static void
test_tap_without_pressure()
{
	struct {
		uint8 sensibility;
		bigtime_t duration;
		bool tap;
	} kCases[] = {
		// the longest tap is 50 ms + 5 ms per step of the slider, at most
		// the tap timeout of 200 ms
		{ 20, 100000, true },
		{ 20, 140000, true },
		{ 20, 170000, false },
		{ 40, 170000, true },
		{ 50, 190000, true },
		{ 5, 60000, true },
		{ 5, 100000, false },
		{ 0, 50000, false },
	};

	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		uint32 buttons = tap(kCases[i].sensibility, kCases[i].duration);
		check((buttons == 1) == kCases[i].tap, "tap without pressure",
			"sensitivity %u, %d ms touch: %s", kCases[i].sensibility,
			(int)(kCases[i].duration / 1000),
			buttons == 1 ? "tap" : "no tap");
	}

}


// #pragma mark - HID units


static void
test_pressure_scale()
{
	struct {
		uint32 value, minimum, maximum;
		uint8 expected;
	} kCases[] = {
		{ 0, 0, 255, 1 },
		{ 255, 0, 255, HID_TOUCHPAD_MAX_PRESSURE },
		{ 128, 0, 255, 100 },
		{ 300, 0, 255, HID_TOUCHPAD_MAX_PRESSURE },
		{ 5, 10, 1023, 1 },
		{ 1023, 10, 1023, HID_TOUCHPAD_MAX_PRESSURE },
	};

	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		uint8 pressure = hid_touchpad_pressure(kCases[i].value,
			kCases[i].minimum, kCases[i].maximum);
		check(pressure == kCases[i].expected, "HID pressure",
			"%u of %u..%u: %u, expected %u", kCases[i].value,
			kCases[i].minimum, kCases[i].maximum, pressure,
			kCases[i].expected);
	}

	// With pressure, the slider keeps its meaning: at the default a light
	// touch taps, at 5 only one of more than 3/4 of the range does.
	touchpad_specs specs = hid_specs();
	specs.realMaxPressure = HID_TOUCHPAD_MAX_PRESSURE;
	struct {
		uint8 sensibility;
		uint8 pressure;
		bool tap;
	} kTaps[] = {
		{ 20, 20, true },
		{ 20, 5, false },
		{ 5, 120, false },
		{ 5, 170, true },
	};
	for (size_t i = 0; i < sizeof(kTaps) / sizeof(kTaps[0]); i++) {
		TestPad pad(specs, kTaps[i].sensibility);
		pad.Touch(1500, 900, kTaps[i].pressure);
		snooze(80000);
		mouse_movement up = pad.Lift();
		check((up.buttons == 1) == kTaps[i].tap, "tap with pressure",
			"sensitivity %u, pressure %u: %s", kTaps[i].sensibility,
			kTaps[i].pressure, up.buttons == 1 ? "tap" : "no tap");
	}
}


int
main()
{
	test_legacy_unchanged();
	test_legacy_tap_unchanged();
	test_tap_without_pressure();
	test_pressure_scale();

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
