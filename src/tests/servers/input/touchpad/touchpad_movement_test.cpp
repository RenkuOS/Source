/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Tests input_server's touchpad movement maker (movement_maker.cpp) and
	the HID touchpad unit helpers (hid_shared/TouchpadUnits.h):

	- a pad that reports no physical size (every PS/2 driver) still moves the
	  pointer exactly as before: the totals are those of the old code,
	- a pad that reports its physical size moves the pointer by the same
	  amount per millimetre, however slowly or quickly the finger moves and
	  whatever the resolution of the pad, and keeps still under a resting
	  finger, even one that wobbles a bit,
	- on a pad without pressure, the tap sensitivity sets the longest touch
	  that is still a tap, instead of being either "always" or "off",
	- the conversions of HID physical extents and tip pressure,
	- a new TouchpadMovement starts without a held button, whatever was in
	  memory before.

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


/*!	A TouchpadMovement in memory that is filled with \a fill before it is
	constructed, so that a test sees what an uninitialized member would do.
*/
class TestPad {
public:
	TestPad(const touchpad_specs& specs, uint8 tapSensibility,
		uint8 fill = 0)
	{
		fStorage = malloc(sizeof(TouchpadMovement));
		memset(fStorage, fill, sizeof(TouchpadMovement));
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
		return Send(event);
	}

	mouse_movement Lift()
	{
		touchpad_movement event = {};
		event.fingerWidth = 4;
		return Send(event);
	}

	mouse_movement Send(const touchpad_movement& event)
	{
		mouse_movement result;
		fMovement->EventToMovement(&event, &result, fRepeatTimeout);
		return result;
	}

	bigtime_t fRepeatTimeout;
private:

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


// #pragma mark - pads without a physical size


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
	// 91cb9c6f4e, before the physical size was used. A pad that reports no
	// physical size must keep them.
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
test_cancel_tap()
{
	TestPad pad(synaptics_specs(), 20);
	touchpad_movement touch = {};
	touch.xPosition = touch.yPosition = 3000;
	touch.zPressure = 40;
	touch.fingers = 3; // slots 0 and 1
	touch.fingerWidth = 0;
	pad.Send(touch);

	// A lost position can look like a lift. A timed out read can
	// repeat the last event, so the cancellation has to survive replay.
	touchpad_movement edgeSample = {};
	edgeSample.fingerWidth = B_TOUCHPAD_CANCEL_TAP | 4;
	mouse_movement first = pad.Send(edgeSample);
	mouse_movement repeat = pad.Send(edgeSample);
	check(first.buttons == 0 && repeat.buttons == 0
		&& pad.fRepeatTimeout == B_INFINITE_TIMEOUT, "edge contact",
		"buttons %d, %d", first.buttons, repeat.buttons);
	pad.Send(touch);
	check(pad.Lift().buttons == kRightButton, "tap after edge contact",
		"a fresh two-finger tap still clicks");

	// A press with no position can be followed by a valid position
	// on release. The position must not arm another tap.
	TestPad edge(synaptics_specs(), 20);
	edgeSample.buttons = kLeftButton;
	check(edge.Send(edgeSample).buttons == kLeftButton, "physical click",
		"edge contact passed the press");
	touch.fingers = B_ONE_FINGER;
	touch.fingerWidth = B_TOUCHPAD_CANCEL_TAP | 5;
	mouse_movement release = edge.Send(touch);
	check(release.buttons == 0 && edge.Lift().buttons == 0,
		"physical release", "lifting after a release did not click again");

	// The width still describes a moving finger when the button comes up.
	TestPad drag(synaptics_specs(), 20);
	touch.buttons = kLeftButton;
	touch.fingerWidth = 5;
	drag.Send(touch);
	touch.xPosition += 160;
	touch.buttons = 0;
	touch.fingerWidth |= B_TOUCHPAD_CANCEL_TAP;
	release = drag.Send(touch);
	check(release.buttons == 0 && release.xdelta > 0, "drag release",
		"buttons %d, last motion %d", release.buttons, release.xdelta);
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


// #pragma mark - pads with a physical size


//! A HID touchpad 120 x 72 mm with 25 units per millimetre.
static touchpad_specs
hid_specs(uint16 widthUnits = 3000, uint16 heightUnits = 1800,
	uint16 widthTenthMM = 1200)
{
	touchpad_specs specs = {};
	specs.edgeMotionWidth = widthUnits * 55 / 4000;
	specs.width = widthTenthMM;
	specs.areaEndX = widthUnits;
	specs.areaEndY = heightUnits;
	// no pressure
	specs.minPressure = 0;
	specs.realMaxPressure = 0;
	specs.maxPressure = 255;
	return specs;
}


static void
test_physical_mapping()
{
	// 85 Synaptics units per millimetre (Synaptics PS/2 TouchPad Interfacing
	// Guide, section 3.2.4) divided by 12 per pointer unit: 7.08 pointer units
	// per millimetre, so 60 mm are 425.
	const int32 kExpected = 60 * 85 / 12;

	struct {
		const char* name;
		uint16 widthUnits, widthTenthMM;
		int32 dx, steps;
	} kCases[] = {
		{ "25 units/mm, 1 unit per report", 3000, 1200, 1, 1500 },
		{ "25 units/mm, 7 units per report", 3000, 1200, 7, 214 },
		{ "25 units/mm, 150 units per report", 3000, 1200, 150, 10 },
		{ "10 units/mm, 1 unit per report", 1200, 1200, 1, 600 },
		{ "40 units/mm, 2 units per report", 4800, 1200, 2, 1200 },
	};

	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		TestPad pad(hid_specs(kCases[i].widthUnits, 1800,
			kCases[i].widthTenthMM), 20);
		Totals right = swipe(pad, 100, 900, kCases[i].dx, 0, kCases[i].steps);
		Totals left = swipe(pad, 100 + kCases[i].dx * kCases[i].steps, 900,
			-kCases[i].dx, 0, kCases[i].steps);
		// The hysteresis holds back at most about one pointer unit.
		int32 distance = kCases[i].dx * kCases[i].steps;
		int32 expected = kExpected * distance
			/ (60 * kCases[i].widthUnits / (kCases[i].widthTenthMM / 10));
		check(abs(right.x - expected) <= 2 && abs(left.x + expected) <= 2
				&& right.y == 0 && left.y == 0,
			"physical mapping", "%s: moved %d / %d, expected %d",
			kCases[i].name, right.x, left.x, expected);
	}
}


static void
test_physical_vertical()
{
	// The driver gives both axes the same resolution, so 30 mm are 212
	// pointer units on y too. (The bottom 15 % of the pad scroll.)
	TestPad pad(hid_specs(), 20);
	Totals totals = swipe(pad, 1500, 400, 0, 3, 250);
	check(abs(totals.y - 30 * 85 / 12) <= 2 && totals.x == 0,
		"physical mapping, vertical", "moved %d, %d, expected 0, %d",
		totals.x, totals.y, 30 * 85 / 12);
}


static void
test_zero_delta_frames()
{
	// A diagonal that is mostly horizontal: y changes by 1 unit in only every
	// fourth report. The old code dropped what y had gathered on each of the
	// other reports, and the pointer went nearly horizontally.
	TestPad pad(hid_specs(), 20);
	Totals totals = {};
	for (int32 i = 0; i <= 1200; i++) {
		mouse_movement movement = pad.Touch(100 + i, 400 + i / 4);
		totals.x += movement.xdelta;
		totals.y += movement.ydelta;
	}
	pad.Lift();
	// 1200 units are 48 mm, 300 units are 12 mm
	check(abs(totals.x - 48 * 85 / 12) <= 2
			&& abs(totals.y - 12 * 85 / 12) <= 2,
		"accumulator across zero-delta reports", "moved %d, %d, expected %d, %d",
		totals.x, totals.y, 48 * 85 / 12, 12 * 85 / 12);
}


static void
test_resting_finger()
{
	// A finger that rests and wobbles by a unit (0.04 mm) does not move the
	// pointer: what is kept of a pointer unit does not add up.
	TestPad pad(hid_specs(), 20);
	Totals totals = {};
	static const int32 kNoise[] = { 0, 1, 0, -1, 1, 1, 0, -1, -1, 0 };
	for (int32 i = 0; i < 200; i++) {
		int32 n = kNoise[i % 10];
		mouse_movement movement = pad.Touch(1500 + n, 900 - n);
		if (movement.xdelta != 0 || movement.ydelta != 0)
			totals.events++;
	}
	pad.Lift();
	check(totals.events == 0, "resting finger",
		"%d pointer movements from a resting finger", totals.events);
}


static void
test_wobbling_finger()
{
	// A finger that rests and wobbles by up to 4 units (0.16 mm) does not
	// move the pointer back and forth either, also when it rests where the
	// pointer is about to move by a unit.
	TestPad pad(hid_specs(), 20);
	Totals totals = {};
	static const int32 kNoise[] = { 0, 4, 0, 4, 2, 0, 4, 1, 0, 3 };
	for (int32 i = 0; i < 200; i++) {
		mouse_movement movement = pad.Touch(1500 + kNoise[i % 10],
			900 + kNoise[(i + 3) % 10]);
		if (movement.xdelta != 0 || movement.ydelta != 0)
			totals.events++;
	}
	pad.Lift();
	check(totals.events == 0, "wobbling finger",
		"%d pointer movements from a resting finger", totals.events);
}


static void
test_initial_state()
{
	// Whatever was in memory before, the first touch moves no button and asks
	// for no repeated events, and a touch too long for a tap clicks nothing.
	static const uint8 kFills[] = { 0x01, 0x55, 0xff };
	for (size_t i = 0; i < sizeof(kFills) / sizeof(kFills[0]); i++) {
		for (int hid = 0; hid < 2; hid++) {
			TestPad pad(hid ? hid_specs() : synaptics_specs(), 20, kFills[i]);
			mouse_movement down = hid ? pad.Touch(1500, 900)
				: pad.Touch(3000, 3000);
			bigtime_t repeat = pad.fRepeatTimeout;
			snooze(300000);
			mouse_movement up = pad.Lift();
			check(down.buttons == 0 && up.buttons == 0
					&& repeat == B_INFINITE_TIMEOUT,
				"initial state", "%s pad over 0x%02x: buttons 0x%x, 0x%x, "
				"repeat %s", hid ? "HID" : "PS/2", kFills[i], down.buttons,
				up.buttons, repeat == B_INFINITE_TIMEOUT ? "none" : "50 ms");
		}
	}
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

	// a touch that moves the pointer is no tap, however short
	TestPad pad(hid_specs(), 50);
	for (int32 i = 0; i < 10; i++)
		pad.Touch(1000 + i * 10, 900);
	mouse_movement up = pad.Lift();
	check(up.buttons == 0, "tap without pressure", "4 mm swipe: %s",
		up.buttons == 1 ? "tap" : "no tap");
}


// #pragma mark - HID units


static void
test_physical_size()
{
	struct {
		const char* name;
		int32 minimum, maximum;
		uint8 exponent;
		uint32 unit;
		uint32 expected;
	} kCases[] = {
		// 0x11: centimetre, exponent nibble 0xe: -2
		{ "cm, 10^-2", 0, 1200, 0x0e, 0x11, 1200 },
		// exponent as a whole byte, as some descriptors give it
		{ "cm, 10^-2 as a byte", 0, 1200, 0xfe, 0x11, 1200 },
		{ "cm, 10^-1", 0, 106, 0x0f, 0x11, 1060 },
		// 0x13: inch
		{ "inch, 10^-3", 0, 4724, 0x0d, 0x13, 1199 },
		{ "inch, 10^-2", 0, 472, 0x0e, 0x13, 1198 },
		{ "no unit", 0, 1200, 0x0e, 0x00, 0 },
		{ "not a length", 0, 1200, 0x0e, 0x101, 0 },
		{ "no physical range", 0, 0, 0x0e, 0x11, 0 },
		{ "too large", 0, 0x7fffffff, 0x00, 0x11, 0 },
	};

	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		uint32 size = hid_touchpad_physical_size(kCases[i].minimum,
			kCases[i].maximum, kCases[i].exponent, kCases[i].unit);
		check(size == kCases[i].expected, "HID physical size",
			"%s: %u, expected %u", kCases[i].name, size, kCases[i].expected);
	}
}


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
	test_cancel_tap();
	test_physical_mapping();
	test_physical_vertical();
	test_zero_delta_frames();
	test_resting_finger();
	test_wobbling_finger();
	test_initial_state();
	test_tap_without_pressure();
	test_physical_size();
	test_pressure_scale();

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
