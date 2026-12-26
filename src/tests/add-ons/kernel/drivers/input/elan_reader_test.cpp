/*
 * SPDX-License-Identifier: MIT
 * RenkuOS ELAN, elan_reader_test.cpp
 * Verify the events returned by the production read loop, including the
 * tap cancellation passed to input_server. No actual controller is used.
 */

#ifdef NDEBUG
#error ELAN checks require assertions
#endif

#include "ELANReport.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#ifdef __HAIKU__
#	include <OS.h>
#endif


namespace reader {

using uint8 = uint8_t;
using uint16 = uint16_t;
using uint32 = uint32_t;
using int32 = int32_t;
using bigtime_t = int64_t;
using status_t = int;

#ifndef __HAIKU__
enum {
	B_OK, B_TIMED_OUT, B_DEV_NOT_READY, B_INTERRUPTED,
	B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT, B_CAN_INTERRUPT
};
static const bigtime_t B_INFINITE_TIMEOUT = INT64_MAX;
#define max_c(a, b) ((a) > (b) ? (a) : (b))
#define min_c(a, b) ((a) < (b) ? (a) : (b))
#endif
#define ERROR(...) ((void)0)

#include "movement.inc"


static bigtime_t sNow = 1;
static bigtime_t system_time() { return sNow; }


static status_t
snooze_etc(bigtime_t interval, int, int)
{
	sNow += interval;
	return B_OK;
}


struct InputReadyLine {
	bool asserted = true;
	bool IsAsserted() const { return asserted; }
	bool IsInterrupt() const { return true; }
};


struct ELANDevice {
	InputReadyLine* fInputReady;
	bool fRemoved;
	uint8 frame[ELAN_MAX_REPORT_LENGTH];
#include "state.inc"

	status_t _Receive(uint8* dest, size_t length)
	{
		memcpy(dest, frame, length);
		return B_OK;
	}

	status_t _ReadReport(touchpad_movement*, bigtime_t);
	bigtime_t _NextBlindRead() const;
	void _TrackPosition(touchpad_movement*, int);
	int _ClickFingers(int, const elan_finger**) const;
	bool _EmulateButtons(touchpad_movement*, int);
	void _ResetContact();
};


#include "reader.inc"


static void
test_reader(uint8 length)
{
	InputReadyLine line;
	ELANDevice pad = {};
	pad.fInputReady = &line;
	pad.fMaxX = pad.fMaxY = 100;
	pad.fReportLength = sizeof(pad.frame);
	uint8* data = pad.frame;
	data[0] = length;
	data[2] = length == 34 ? 0x5d : 0x60;
	data[3] = 0x18; // two packed contacts
	data[5] = 25;
	data[10] = 75;
	data[length == 34 ? 6 : 7] = 50;
	data[length == 34 ? 11 : 12] = 50;
	data[8] = data[13] = 40;

	touchpad_movement event = {};
	auto read = [&](status_t expected = B_OK, bigtime_t timeout = 24000) {
		sNow += 10000;
		status_t status = pad._ReadReport(&event, timeout);
		assert(status == expected);
	};

	// A light touch may set bit 6 of byte 30. Follow the contact mask
	// through the lift so the tap works whether that bit is set or not.
	read();
	assert(event.fingers == 3 && event.buttons == 0 && event.fingerWidth == 0);
	data[30] = 0x40;
	read();
	assert(event.fingers == 3 && event.buttons == 0);
	data[3] = 0;
	read();
	assert(event.buttons == BUTTON_RIGHT);
	read();
	assert(event.buttons == 0);
	data[30] = 0;

	// One resting finger past the edge must not suppress motion or
	// turn the lost coordinate into a tap. It is normal traffic.
	data[3] = 0x18;
	read();
	data[10] = 101;
	read();
	assert(event.fingers == 1 && event.buttons == 0);
	assert(event.fingerWidth == (B_TOUCHPAD_CANCEL_TAP | 4));
	uint32 start = event.xPosition;
	for (int i = 1; i <= 12; i++) {
		data[5]++;
		read();
		assert(event.fingers == 1 && event.xPosition == start + i);
	}
	data[3] = 0x10;
	data[5] = 101;
	read();
	assert(event.fingers == 0 && event.buttons == 0 && pad.fBadReports == 0);
	data[10] = 75;

	// A return across the edge in the same slot isn't a fresh tap.
	data[5] = 50;
	read();
	assert(event.fingers == 2 && event.buttons == 0);
	assert(event.fingerWidth == (B_TOUCHPAD_CANCEL_TAP | 4));
	data[3] = 0;
	read();
	assert(event.buttons == 0);

	// A quick two-finger move can end before input_server scrolls.
	data[3] = 0x18;
	data[5] = 25;
	read();
	data[5] = 55;
	read();
	data[3] = 0;
	read();
	assert(event.buttons == 0);
	assert(event.fingerWidth == (B_TOUCHPAD_CANCEL_TAP | 4));

	// No valid position on the press. A release with two fingers must
	// neither arm a tap in input_server nor produce a second click here.
	data[3] = 0x09;
	data[5] = 101;
	read();
	assert(event.buttons == BUTTON_LEFT && event.fingers == 0);
	data[3] = 0x18;
	data[5] = 25;
	read();
	assert(event.buttons == 0);
	assert(event.fingerWidth == (B_TOUCHPAD_CANCEL_TAP | 5));
	data[3] = 0;
	read();
	assert(event.buttons == 0 && event.fingerWidth == 4);

	// A blind read may repeat a short report with different padding.
	line.asserted = false;
	pad.fLineSilent = true;
	if (length < sizeof(pad.frame))
		data[length]++;
	read(B_TIMED_OUT);
	data[3] = 0x09;
	data[5] = 101;
	read();
	assert(pad.fLineSilent && event.buttons == BUTTON_LEFT);
	pad.fLineSilent = false;
	data[3] = 0x08;
	read(B_OK, B_INFINITE_TIMEOUT);
	assert(pad.fLineSilent && event.buttons == 0);
	data[3] = 0x09;
	read();
	assert(event.buttons == BUTTON_LEFT);
	line.asserted = true;
	data[3] = 0x08;
	read();
	assert(!pad.fLineSilent && event.buttons == 0);
	assert(event.fingerWidth == (B_TOUCHPAD_CANCEL_TAP | 4));

	// Known non-touch frames should leave all ten log entries available.
	for (int id : {0x5e, 0x5f}) {
		data[2] = id;
		read(B_TIMED_OUT);
	}
	assert(pad.fBadReports == 0);
	data[2] = 0xee;
	read(B_TIMED_OUT);
	assert(pad.fBadReports == 10);
}

} // namespace reader


int
main()
{
	for (int length : {34, 39})
		reader::test_reader(length);
	std::puts("PASS ELAN contacts, taps, button releases and blind reads");
}
/* end of elan_reader_test.cpp */
