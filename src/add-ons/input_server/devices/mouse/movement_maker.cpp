/*
 * Copyright 2008-2011, Clemens Zeidler <haiku@clemens-zeidler.de>
 * Copyright 2022-2025, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 *		Augustin Cavalier <waddlesplash@gmail.com>
 *		Adrien Destugues <pulkomandy@pulkomandy.tk>
 *		Axel Dörfler <axeld@pinc-software.de>
 *		Fredrik Holmqvist <fredrik.holmqvist@gmail.com>
 *		Michael Kanis <mks@skweez.net>
 *		Sylvain Kerjean <sylvain_kerjean@hotmail.com>
 *		Murai Takashi <tmurai01@gmail.com>
 *		PawanYr <pawan.yerramilli@gmail.com>
 *		Samuel Rodríguez Pérez <samuelrp84@gmail.com>
 *		Clemens Zeidler <clemens.zeidler@googlemail.com>
 *		Nathan Patrizi <nathan.patrizi@gmail.com>
 */

#include "movement_maker.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <util/BitUtils.h>

//#define TRACE_MOVEMENT_MAKER

#ifdef TRACE_MOVEMENT_MAKER
#	include <String.h>
#	include <headers/private/shared/FunctionTracer.h>

	static int32 sFunctionDepth = -1;
#	define CALLED(x...)	FunctionTracer _ft(debug_printf, this, __PRETTY_FUNCTION__, sFunctionDepth)
#	define TRACE(x...)	do { BString _to; \
							_to.Append(' ', (sFunctionDepth + 1) * 2); \
							char _extra[1024]; \
							sprintf(_extra, x); \
							debug_printf("%p -> %s%s", this, _to.String(), _extra); \
						} while (0)
#	define LOG_EVENT(text...) do {} while (0)
#	define LOG_ERROR(text...) TRACE(text)
#else
#	define TRACE(x...)
#	define CALLED(x...)
#	define LOG_ERROR(x...)  do { debug_printf(x); } while(0)
#	define LOG_EVENT(x...)
#endif


// magic constants
#define SYN_WIDTH				(4100)
#define SYN_HEIGHT				(3140)

// The resolution of a Synaptics touchpad, in units per millimetre: the
// Synaptics PS/2 TouchPad Interfacing Guide (511-000275-01 Rev. B), section
// 3.2.4, gives 85 x 94 as typical. SYN_WIDTH is about the width of such a pad.
static const float kSynapticsUnitsPerMM = 85;

// Synaptics units per pointer unit, as in _GetRawMovement()
static const float kTranslation = 12;

// A resting finger wobbles. On a pad with a known size, the position follows
// the finger only once it is more than this away from it (0.15 mm), so that
// the pointer does not move back and forth by a unit.
static const float kHysteresis = kSynapticsUnitsPerMM * 0.15f;

// Click stabilization window and breakout threshold (in pixels^2) to absorb
// fingertip roll when pressing/releasing a mechanical clickpad switch.
static const bigtime_t kClickStabilizeWindow = 80000;
static const int32 kClickStabilizeThresholdSq = 36;

// Quick tap release timeout (10 ms) so taps release crisply without a 200 ms
// stuck-button hold.
static const bigtime_t kTapReleaseTimeout = 10000;

// Two-finger scroll breakout deadzone (raw pad units) so stationary 2-finger
// taps never emit stray scroll ticks or cancel right-click taps.
static const int32 kTwoFingerScrollDeadzone = 40;

// Inertial two-finger scroll parameters.
static const bigtime_t kInertiaFlickWindow = 80000;
static const bigtime_t kInertiaTickInterval = 16000;
static const float kInertiaMinLaunchSpeed = 2.0f;
static const float kInertiaStopSpeed = 0.8f;
static const float kInertiaMaxSpeed = 60.0f;
static const float kInertiaDecayPerFrame = 0.91f;

// Three-finger drag breakout threshold (pixels^2) so quick 3-finger taps still
// register as middle clicks while sliding 3 fingers drags smoothly.
static const float kThreeFingerDragThresholdSq = 64.0f;

// Four-finger workspace swipe threshold (in raw pad coordinates).
static const int32 kFourFingerSwipeThreshold = 350;


static int32
make_small(float value)
{
	return (int32)truncf(value);
}

/*!	Returns the movement, in steps before the acceleration, that gives
	\a steps once accelerated by _GetRawMovement().
*/
static inline float
unaccelerate(float steps, float acceleration)
{
	if (steps > 1.0)
		return 1.0 + (steps - 1.0) / acceleration;
	if (steps < -1.0)
		return -1.0 + (steps + 1.0) / acceleration;
	return steps;
}

static inline int
finger_count(const touchpad_movement* event)
{
	if (event->fingers != 0)
		return count_set_bits(event->fingers);
	// Legacy Synaptics fallback when driver does not populate fingers mask
	if (event->fingerWidth == 0)
		return 2;
	if (event->fingerWidth == 1)
		return 3;
	return (event->fingerWidth >= 4 && event->fingerWidth <= 7) ? 1 : 0;
}


//!	Returns \a position moved towards \a finger until it is kHysteresis away.
static float
follow(float position, float finger)
{
	if (finger > position + kHysteresis)
		return finger - kHysteresis;
	if (finger < position - kHysteresis)
		return finger + kHysteresis;
	return position;
}

static inline bool
two_fingers(const touchpad_movement* event)
{
	return finger_count(event) == 2;
}


static inline bool
two_or_more_fingers(const touchpad_movement* event)
{
	return finger_count(event) >= 2;
}


static inline bool
three_fingers(const touchpad_movement* event)
{
	return finger_count(event) == 3;
}


static inline bool
three_or_more_fingers(const touchpad_movement* event)
{
	return finger_count(event) >= 3;
}


static inline bool
four_fingers(const touchpad_movement* event)
{
	return finger_count(event) >= 4;
}


// #pragma mark -


MovementMaker::MovementMaker()
	:
	xDelta(0),
	yDelta(0),
	scrolling_x(0),
	scrolling_y(0),
	fSettings(kDefaultTouchpadSettings),
	fSpeed(1),
	fAreaWidth(1),
	fAreaHeight(1),
	fMovementMakerStarted(false),
	fPreviousX(0),
	fPreviousY(0),
	fDeltaSumX(0),
	fDeltaSumY(0),
	fIdlePacketsX(0),
	fIdlePacketsY(0),
	fUnitScale(0),
	fPositionX(0),
	fPositionY(0),
	fSmallMovement(3)
{
	memset(&fSpecs, 0, sizeof(fSpecs));
}


void
MovementMaker::SetSettings(const touchpad_settings& settings)
{
	CALLED();

	fSettings = settings;
}


void
MovementMaker::SetSpecs(const touchpad_specs& specs)
{
	CALLED();

	fSpecs = specs;

	// A driver can report an empty area or one wider than 32767; both are
	// divisors below, so keep them in range.
	fAreaWidth = min_c(max_c((int32)fSpecs.areaEndX - fSpecs.areaStartX, 1),
		INT16_MAX);
	fAreaHeight = min_c(max_c((int32)fSpecs.areaEndY - fSpecs.areaStartY, 1),
		INT16_MAX);

	// calibrated on the synaptics touchpad; a wider pad would get speed 0
	fSpeed = min_c(max_c(SYN_WIDTH / fAreaWidth, 1), INT8_MAX);
	fSmallMovement = 3 / fSpeed;

	// A pad that gives its physical width moves the pointer by the same
	// distance for a millimetre as a Synaptics pad does, rather than across
	// the screen by the same part for the same part of the pad: a large pad
	// is not slower than a small one. The driver gives y the resolution of
	// x.
	fUnitScale = 0;
	if (fSpecs.width != 0) {
		fUnitScale = kSynapticsUnitsPerMM * fSpecs.width
			/ (10.0f * fAreaWidth);
	}
}


void
MovementMaker::StartNewMovment()
{
	CALLED();

	if (fSettings.scroll_xstepsize <= 0)
		fSettings.scroll_xstepsize = 1;
	if (fSettings.scroll_ystepsize <= 0)
		fSettings.scroll_ystepsize = 1;

	fMovementMakerStarted = true;
	fDeltaSumX = 0;
	fDeltaSumY = 0;
	fIdlePacketsX = 0;
	fIdlePacketsY = 0;
	scrolling_x = 0;
	scrolling_y = 0;
	fLastScrollRawX = 0;
	fLastScrollRawY = 0;
}


void
MovementMaker::GetMovement(uint32 posX, uint32 posY)
{
	CALLED();

	_GetRawMovement(posX, posY);
}


void
MovementMaker::GetScrolling(uint32 posX, uint32 posY, bool reverse)
{
	CALLED();

	int32 stepsX = 0, stepsY = 0;
	int32 directionMultiplier = reverse ? -1 : 1;

	_GetRawMovement(posX, posY);
	_ComputeAcceleration(fSettings.scroll_acceleration);

	if (fSettings.scroll_xstepsize > 0) {
		fLastScrollRawX = (directionMultiplier * xDelta)
			/ fSettings.scroll_xstepsize;
		scrolling_x += directionMultiplier * xDelta;

		stepsX = make_small(scrolling_x / fSettings.scroll_xstepsize);

		scrolling_x -= stepsX * fSettings.scroll_xstepsize;
		xDelta = stepsX;
	} else {
		fLastScrollRawX = 0;
		scrolling_x = 0;
		xDelta = 0;
	}

	if (fSettings.scroll_ystepsize > 0) {
		fLastScrollRawY = (-1.0f * directionMultiplier * yDelta)
			/ fSettings.scroll_ystepsize;
		scrolling_y += directionMultiplier * yDelta;

		stepsY = make_small(scrolling_y / fSettings.scroll_ystepsize);

		scrolling_y -= stepsY * fSettings.scroll_ystepsize;
		yDelta = -1 * stepsY;
	} else {
		fLastScrollRawY = 0;
		scrolling_y = 0;
		yDelta = 0;
	}
}


void
MovementMaker::_GetRawMovement(uint32 posX, uint32 posY)
{
	CALLED();

	if (fUnitScale > 0) {
		_GetScaledMovement(posX, posY);
		return;
	}

	// calibrated on the synaptics touchpad
	posX = posX * SYN_WIDTH / fAreaWidth;
	posY = posY * SYN_HEIGHT / fAreaHeight;

	const float acceleration = 0.8;
	const float translation = 12.0;

	if (fMovementMakerStarted) {
		fMovementMakerStarted = false;
		// init delta tracking
		fPreviousX = posX;
		fPreviousY = posY;
		// deltas are automatically reset
	}

	// Reset an axis's accumulated sub-pixel remainder if it pauses for
	// several consecutive packets (preventing off-axis drift during long
	// single-axis drags/scrolls) or reverses direction, while keeping
	// remainders across short pauses on shallow diagonal moves. Note that
	// this threshold is packet-based rather than time-based, so very shallow
	// diagonals whose slower axis steps less often than every 4 packets still
	// reset on high-rate touchpads.
	const uint8 kMaxIdlePacketsBeforeReset = 4;

	int diffX = posX - fPreviousX;
	if ((diffX > -fSmallMovement && diffX < -1)
		|| (diffX > 1 && diffX < fSmallMovement)) {
		diffX /= 2;
	}

	int diffY = posY - fPreviousY;
	if ((diffY > -fSmallMovement && diffY < -1)
		|| (diffY > 1 && diffY < fSmallMovement)) {
		diffY /= 2;
	}

	if (diffX == 0 && diffY == 0) {
		fDeltaSumX = 0;
		fDeltaSumY = 0;
		fIdlePacketsX = 0;
		fIdlePacketsY = 0;
	} else {
		if (diffX == 0) {
			if (fIdlePacketsX < kMaxIdlePacketsBeforeReset)
				fIdlePacketsX++;
			if (fIdlePacketsX >= kMaxIdlePacketsBeforeReset)
				fDeltaSumX = 0;
		} else {
			fIdlePacketsX = 0;
			if ((fDeltaSumX > 0 && diffX < 0) || (fDeltaSumX < 0 && diffX > 0))
				fDeltaSumX = diffX;
			else
				fDeltaSumX += diffX;
		}

		if (diffY == 0) {
			if (fIdlePacketsY < kMaxIdlePacketsBeforeReset)
				fIdlePacketsY++;
			if (fIdlePacketsY >= kMaxIdlePacketsBeforeReset)
				fDeltaSumY = 0;
		} else {
			fIdlePacketsY = 0;
			if ((fDeltaSumY > 0 && diffY < 0) || (fDeltaSumY < 0 && diffY > 0))
				fDeltaSumY = diffY;
			else
				fDeltaSumY += diffY;
		}
	}

	fPreviousX = posX;
	fPreviousY = posY;

	// compute current delta; what is left of it after the whole steps stays
	// in the accumulated delta for the next event, so that a pad reporting
	// often, with small steps each time, does not lose part of the movement
	xDelta = fDeltaSumX / translation;
	yDelta = fDeltaSumY / translation;
	if (xDelta > 1.0)
		xDelta = 1.0 + (xDelta - 1.0) * acceleration;
	else if (xDelta < -1.0)
		xDelta = -1.0 + (xDelta + 1.0) * acceleration;

	if (yDelta > 1.0)
		yDelta = 1.0 + (yDelta - 1.0) * acceleration;
	else if (yDelta < -1.0)
		yDelta = -1.0 + (yDelta + 1.0) * acceleration;

	// the steps made are taken off in raw units, before the acceleration
	float stepX = make_small(xDelta);
	float stepY = make_small(yDelta);
	fDeltaSumX -= unaccelerate(stepX, acceleration) * translation;
	fDeltaSumY -= unaccelerate(stepY, acceleration) * translation;

	xDelta = stepX;
	yDelta = stepY;
}


/*!	_GetRawMovement() for a pad with a known physical size: the movement is
	that of the finger in Synaptics units, less kHysteresis, divided by
	kTranslation. What is left of a pointer unit is kept for the next report,
	as _GetRawMovement() does, but also when the finger did not move on that
	axis in this one: a pad that reports often moves one axis of a shallow
	diagonal only in some reports, and _GetRawMovement() drops what that axis
	gathered in the others. Nor does it halve small movements or slow down
	large ones; the pointer moves by the same distance for a millimetre at any
	speed.
*/
void
MovementMaker::_GetScaledMovement(uint32 posX, uint32 posY)
{
	CALLED();

	float x = posX * fUnitScale;
	float y = posY * fUnitScale;

	if (fMovementMakerStarted) {
		fMovementMakerStarted = false;
		fPositionX = x;
		fPositionY = y;
		fDeltaSumX = 0;
		fDeltaSumY = 0;
	}

	x = follow(fPositionX, x);
	y = follow(fPositionY, y);
	fDeltaSumX += x - fPositionX;
	fDeltaSumY += y - fPositionY;
	fPositionX = x;
	fPositionY = y;
	fPreviousX = (uint32)x;
	fPreviousY = (uint32)y;

	xDelta = truncf(fDeltaSumX / kTranslation);
	yDelta = truncf(fDeltaSumY / kTranslation);
	fDeltaSumX -= xDelta * kTranslation;
	fDeltaSumY -= yDelta * kTranslation;
}


void
MovementMaker::_ComputeAcceleration(int8 accel_factor)
{
	CALLED();

	// acceleration
	float acceleration = 1;
	if (accel_factor != 0) {
		acceleration = 1 + sqrtf(xDelta * xDelta
			+ yDelta * yDelta) * accel_factor / 50.0;
	}

	xDelta = make_small(xDelta * acceleration);
	yDelta = make_small(yDelta * acceleration);
}


// #pragma mark -


#define fTapTimeOUT			250000

// A pad that reports no pressure (minPressure == realMaxPressure) cannot tell
// a light touch from a firm one, so the tap sensitivity sets the longest touch
// that is still a tap instead: kNoPressureTapBase + kNoPressureTapStep per
// step of the sensitivity, at most kNoPressureTapMax. That is 150 ms at the
// default of 20, 100 ms at 10, and kNoPressureTapMax from 30 up.
static const bigtime_t kNoPressureTapBase = 50000;
static const bigtime_t kNoPressureTapStep = 5000;
static const bigtime_t kNoPressureTapMax = 200000;


TouchpadMovement::TouchpadMovement()
	:
	click_speed(500000),
	fMovementStarted(false),
	fScrollingStarted(false),
	fTapStarted(false),
	fTapTime(0),
	fTapMaxDuration(fTapTimeOUT),
	fTapDeltaX(0),
	fTapDeltaY(0),
	fTapClicks(0),
	fTapFingers(0),
	fTapdragStarted(false),
	fPendingTapRelease(false),
	fValidEdgeMotion(false),
	fLastEdgeMotion(0),
	fRestEdgeMotion(0),
	fDoubleClick(false),
	fClickLastTime(0),
	fClickCount(0),
	fButtonsState(0),
	fLatchedClickButton(0),
	fLastRawButtons(0),
	fPrevPhysicalButtons(0),
	fClickStabilizeUntil(0),
	fClickStabilizeAccumX(0),
	fClickStabilizeAccumY(0),
	fWasTwoFingerScrolling(false),
	fTwoFingerScrollBrokenOut(false),
	fScrollStartX(0),
	fScrollStartY(0),
	fWasMultiFinger(false),
	fInertiaActive(false),
	fScrollLockX(0),
	fScrollLockY(0),
	fScrollVelX(0),
	fScrollVelY(0),
	fInertiaAccumX(0),
	fInertiaAccumY(0),
	fLastScrollTime(0),
	fLastInertiaTime(0),
	fThreeFingerActive(false),
	fThreeFingerDragging(false),
	fThreeFingerAccumX(0),
	fThreeFingerAccumY(0),
	fFourFingerActive(false),
	fFourFingerTriggered(false),
	fFourFingerStartX(0),
	fFourFingerStartY(0),
	fPendingSwipeX(0),
	fPendingSwipeY(0)
{
	CALLED();
}

TouchpadMovement::~TouchpadMovement() {
	CALLED();
}


bool
TouchpadMovement::ConsumeWorkspaceSwipe(int32& deltaX, int32& deltaY)
{
	if (fPendingSwipeX == 0 && fPendingSwipeY == 0)
		return false;

	deltaX = fPendingSwipeX;
	deltaY = fPendingSwipeY;
	fPendingSwipeX = 0;
	fPendingSwipeY = 0;
	return true;
}


status_t
TouchpadMovement::EventToMovement(const touchpad_movement* _event, mouse_movement* movement,
	bigtime_t& repeatTimeout)
{
	CALLED();

	if (!movement)
		return B_ERROR;

	TRACE("TM_EVENT: b:0x%" B_PRIx8 " nf:%" B_PRId8 " f:0x%" B_PRIx8
		" x:%" B_PRIu32 " y:%" B_PRIu32 " p:%" B_PRIu8 " w:%" B_PRIu8 "\n",
		_event->buttons,
		count_set_bits(_event->fingers),
		_event->fingers,
		_event->xPosition,
		_event->yPosition,
		_event->zPressure,
		_event->fingerWidth
	);
	TRACE("TM_STATUS: b:0x%" B_PRIx8 " %c%c%c%c%c%c"
		" dx:%" B_PRId32 " dy:%" B_PRId32
		" tcks:%" B_PRId32 " cks:%" B_PRId32 "\n",
		fButtonsState,

		fMovementStarted	? 'M' : 'm',
		fScrollingStarted	? 'S' : 's',
		fTapStarted			? 'T' : 't',
		fTapdragStarted		? 'D' : 'd',
		fValidEdgeMotion	? 'E' : 'e',
		fDoubleClick		? 'C' : 'c',

		fTapDeltaX,
		fTapDeltaY,
		fTapClicks,
		fClickCount
	);

	movement->xdelta = 0;
	movement->ydelta = 0;
	movement->buttons = 0;
	movement->wheel_ydelta = 0;
	movement->wheel_xdelta = 0;
	movement->modifiers = 0;
	movement->clicks = 0;
	movement->timestamp = system_time();

	// If a multi-finger tap release is pending and a physical button press
	// arrives first, emit the tap release now and request an immediate replay
	// so the physical click sees a clean 0 -> pressed transition. When
	// _event->buttons == 0, clear the flag and let normal event handling emit
	// buttons == 0 while still processing any real touch report.
	if (fPendingTapRelease) {
		fPendingTapRelease = false;
		if (_event->buttons != 0) {
			movement->buttons = kNoButton;
			_UpdateButtons(movement);
			repeatTimeout = 0;
			return B_OK;
		}
	}

	// Latch emulated clickpad button changes while the raw hardware button
	// mask stays constant so lifting one finger slightly early does not flip
	// right/middle click identity, while discrete physical button transitions
	// (e.g. L -> L+R -> R) are always re-evaluated immediately.
	touchpad_movement event2 = *_event;
	const bool cancelTap = (event2.fingerWidth & ~B_TOUCHPAD_WIDTH_MASK)
		== B_TOUCHPAD_CANCEL_TAP;
	if (cancelTap) {
		// Keep the real width, motion and button transitions. A lost
		// coordinate can otherwise end a tap in _NoTouchToMovement().
		event2.fingerWidth &= B_TOUCHPAD_WIDTH_MASK;
		fTapStarted = false;
		fTapdragStarted = false;
		fDoubleClick = false;
		fTapClicks = 0;
		fTapFingers = 0;
		fValidEdgeMotion = false;
	}

	if (event2.buttons == 0) {
		fLatchedClickButton = 0;
		fLastRawButtons = 0;
	} else if (_event->buttons == fLastRawButtons && fLatchedClickButton != 0) {
		event2.buttons = fLatchedClickButton;
	} else {
		fLastRawButtons = _event->buttons;
		bool emulated = _ClickFingerButtonEmulator(&event2);
		if (!emulated) {
			uint8 preSoft = event2.buttons;
			_SoftwareButtonAreas(&event2);
			emulated = fSettings.software_button_areas
				&& event2.buttons != preSoft;
		}
		fLatchedClickButton = emulated ? event2.buttons : 0;
	}
	const touchpad_movement* event = &event2;

	// Start a brief click-stabilization window on physical button transitions
	// to suppress finger-pad roll when clicking small UI targets.
	if (event->buttons != fPrevPhysicalButtons) {
		fPrevPhysicalButtons = event->buttons;
		fClickStabilizeUntil = movement->timestamp + kClickStabilizeWindow;
		fClickStabilizeAccumX = 0;
		fClickStabilizeAccumY = 0;
	}

	if ((movement->timestamp - fTapTime) > fTapTimeOUT) {
		if (fTapStarted)
			TRACE("TouchpadMovement: tap gesture timed out\n");
		fTapStarted = false;
		fTapClicks = 0;
		fTapFingers = 0;
	}

	if (fTapStarted) {
		if (fTapFingers < 2 && two_fingers(event))
			fTapFingers = 2;
		else if (fTapFingers < 3 && three_fingers(event))
			fTapFingers = 3;
		else if (four_fingers(event))
			fTapStarted = false;
	}

	if (event->buttons || two_or_more_fingers(event)) {
		fTapClicks = 0;
		fTapdragStarted = false;
		fDoubleClick = false;
		if (event->buttons) {
			fTapStarted = false;
			fThreeFingerActive = false;
			fThreeFingerDragging = false;
			fFourFingerActive = false;
			fFourFingerTriggered = false;
			_StopInertia();
		}
		if ((fSettings.edge_motion
			& (B_EDGE_MOTION_ON_BUTTON_CLICK_MOVE | B_EDGE_MOTION_ON_BUTTON_CLICK_DRAG)) != 0)
			fValidEdgeMotion = false;
	}

	if (event->zPressure >= fSpecs.minPressure
		&& event->zPressure < fSpecs.maxPressure
		&& ((event->fingerWidth >= 4 && event->fingerWidth <= 7)
			|| two_or_more_fingers(event))
		&& (event->xPosition != 0 || event->yPosition != 0)) {
		// Any contact immediately stops inertial scrolling.
		_StopInertia();

		// The touch pad is in touch with at least one finger
		bool isMultiFinger = two_or_more_fingers(event);
		if (fWasMultiFinger && !isMultiFinger)
			StartNewMovment();
		fWasMultiFinger = isMultiFinger;

		if (!_HandleMultiFingerGestures(event, movement)) {
			if (!_CheckScrollingToMovement(event, movement))
				_MoveToMovement(event, movement);
		}
	} else {
		fWasMultiFinger = false;
		_NoTouchToMovement(event, movement);
	}


	// The first good position can arrive on a button release. Don't
	// let _CheckTapStarted() count it as the start of another click.
	if (cancelTap)
		fTapStarted = false;

	if (fPendingTapRelease || fDoubleClick) {
		repeatTimeout = kTapReleaseTimeout;
	} else if (fInertiaActive) {
		repeatTimeout = kInertiaTickInterval;
	} else if (fTapdragStarted || fValidEdgeMotion) {
		// We want the current event to be repeated in 50ms if no other
		// events occur in the interim.
		repeatTimeout = 1000 * 50;
	} else
		repeatTimeout = B_INFINITE_TIMEOUT;

	return B_OK;
}


void
TouchpadMovement::_StopInertia()
{
	fInertiaActive = false;
	fScrollVelX = 0;
	fScrollVelY = 0;
	fInertiaAccumX = 0;
	fInertiaAccumY = 0;
}


void
TouchpadMovement::_StepInertia(mouse_movement* movement)
{
	if (!fInertiaActive)
		return;

	bigtime_t now = movement->timestamp;
	float dt = (now - fLastInertiaTime) / 1000000.0f;
	if (dt < 0.0f)
		dt = 0.0f;
	else if (dt > 0.05f)
		dt = 0.05f;
	fLastInertiaTime = now;

	fInertiaAccumX += fScrollVelX * dt;
	fInertiaAccumY += fScrollVelY * dt;

	int32 stepX = make_small(fInertiaAccumX);
	int32 stepY = make_small(fInertiaAccumY);
	fInertiaAccumX -= stepX;
	fInertiaAccumY -= stepY;

	movement->wheel_xdelta = stepX;
	movement->wheel_ydelta = stepY;

	float decay = powf(kInertiaDecayPerFrame, dt / 0.016f);
	fScrollVelX *= decay;
	fScrollVelY *= decay;

	if (fabsf(fScrollVelX) < kInertiaStopSpeed
		&& fabsf(fScrollVelY) < kInertiaStopSpeed) {
		_StopInertia();
	}
}


bool
TouchpadMovement::_HandleMultiFingerGestures(const touchpad_movement* event,
	mouse_movement* movement)
{
	if (event->buttons != 0)
		return false;

	// Four-finger swipe: switch workspaces left/right/up/down once per gesture.
	if (four_fingers(event)) {
		if (fThreeFingerDragging) {
			fThreeFingerDragging = false;
			fThreeFingerActive = false;
		}
		fScrollingStarted = false;
		fWasTwoFingerScrolling = false;
		fTapStarted = false;

		if (!fFourFingerActive) {
			fFourFingerActive = true;
			fFourFingerTriggered = false;
			fFourFingerStartX = (int32)event->xPosition;
			fFourFingerStartY = (int32)event->yPosition;
		} else if (!fFourFingerTriggered) {
			int32 dx = (int32)event->xPosition - fFourFingerStartX;
			int32 dy = (int32)event->yPosition - fFourFingerStartY;
			int32 dir = fSettings.scroll_twofinger_natural_scrolling ? -1 : 1;
			if (abs(dx) >= kFourFingerSwipeThreshold
				&& abs(dx) > abs(dy) * 3 / 2) {
				fPendingSwipeX = (dx > 0) ? dir : -dir;
				fFourFingerTriggered = true;
			} else if (abs(dy) >= kFourFingerSwipeThreshold
				&& abs(dy) > abs(dx) * 3 / 2) {
				fPendingSwipeY = (dy > 0) ? -dir : dir;
				fFourFingerTriggered = true;
			}
		}

		movement->buttons = kNoButton;
		_UpdateButtons(movement);
		return true;
	}

	if (fFourFingerActive) {
		fFourFingerActive = false;
		fFourFingerTriggered = false;
		fMovementStarted = false;
		// Suppress accidental 1/2/3-finger tap while lifting from a 4-finger swipe.
		fTapStarted = false;
		return true;
	}

	// Three-finger drag: sliding with 3 fingers drags with the primary button
	// while a stationary quick 3-finger tap still emits a middle click on lift.
	if (three_fingers(event)) {
		fScrollingStarted = false;
		fWasTwoFingerScrolling = false;

		if (!fThreeFingerActive) {
			fThreeFingerActive = true;
			fThreeFingerDragging = false;
			fThreeFingerAccumX = 0;
			fThreeFingerAccumY = 0;
			fMovementStarted = true;
			StartNewMovment();
			_CheckTapStarted(event);
			movement->buttons = kNoButton;
			_UpdateButtons(movement);
			return true;
		}

		GetMovement(event->xPosition, event->yPosition);
		if (!fThreeFingerDragging) {
			fThreeFingerAccumX += xDelta;
			fThreeFingerAccumY += yDelta;
			float distSq = fThreeFingerAccumX * fThreeFingerAccumX
				+ fThreeFingerAccumY * fThreeFingerAccumY;
			if (distSq >= kThreeFingerDragThresholdSq) {
				fThreeFingerDragging = true;
				fTapStarted = false;
				fTapClicks = 0;
				movement->xdelta = make_small(fThreeFingerAccumX);
				movement->ydelta = make_small(fThreeFingerAccumY);
				fThreeFingerAccumX -= movement->xdelta;
				fThreeFingerAccumY -= movement->ydelta;
				movement->buttons = kLeftButton;
				_UpdateButtons(movement);
			}
		} else {
			movement->xdelta = make_small(xDelta);
			movement->ydelta = make_small(yDelta);
			movement->buttons = kLeftButton;
			_UpdateButtons(movement);
		}
		return true;
	}

	if (fThreeFingerActive) {
		bool wasDragging = fThreeFingerDragging;
		fThreeFingerActive = false;
		fThreeFingerDragging = false;
		if (wasDragging) {
			// Release left button cleanly when fingers drop out of 3-finger drag.
			fMovementStarted = false;
			fTapStarted = false;
			movement->buttons = kNoButton;
			_UpdateButtons(movement);
			return true;
		}
	}

	return false;
}


bool
TouchpadMovement::_ClickFingerButtonEmulator(touchpad_movement *event) {
	CALLED();

	if (event->buttons != 0) {
		// ClickFinger behaviour.
		// Simulate with 2 fingers click => right button click
		// Simulate with 3 fingers click => middle button click
		if (fSettings.finger_click && two_fingers(event)) {
			event->buttons = 2;
			return true;
		} else if (fSettings.finger_click && three_fingers(event)) {
			event->buttons = 4;
			return true;
		}
	}

	return false;
}


void
TouchpadMovement::_SoftwareButtonAreas(touchpad_movement *event) {
	CALLED();

	// Software button areas.
	// - Emulation of button areas as clickpads do not have separated physical buttons from the one
	//   overlapping the touch area.
	// - Pretend the the same button is still pressed if the finger hasn't been released regardless
	//   of its current possition.
	// TODO:
	// - Implement top button area.
	// - Implement trackpoint emulator in an area.
	//   i.e.: small centered square on the top of the clickpad.
	// - Make the areas configurable from settings and Input preference app.
	//   i.e.: to allow switch left and right buttons, etc.
	if (event->buttons != 0) {
		if (fSettings.software_button_areas) {
			if (fButtonsState == 0) {
				uint32 evaluatePositionX = (event->xPosition == 0) ? fPreviousX : event->xPosition;
				uint32 evaluatePositionY = (event->yPosition == 0) ? fPreviousY : event->yPosition;
				if (evaluatePositionY > 0 && evaluatePositionY < (uint32) fSpecs.areaEndY / 5) {
					#if 0
					// 2 software buttons:
					// - Emulates right buttom hardcoded to half left side of the touchpad,
					//   otherwise left button.
					if (evaluatePositionX > (uint32) fSpecs.areaEndX / 2) {
						event->buttons = 2;
					} else {
						event->buttons = 1;
					}
					#else
					// 3 software buttons where the the middle button uses 1/6 of the area.
					if (evaluatePositionX > (uint32) fSpecs.areaEndX / 12 * 7) {
						event->buttons = 2;
					} else if (evaluatePositionX > (uint32) fSpecs.areaEndX / 12 * 5) {
						// Middle button area smaller than left and right buttons' area.
						event->buttons = 4;
					} else {
						event->buttons = 1;
					}
					#endif
				}
			} else {
				event->buttons = fButtonsState;
			}
		}
	}
}

// in pixel per second
const int32 kEdgeMotionSpeed = 200;


bool
TouchpadMovement::_EdgeMotion(const touchpad_movement *event, mouse_movement *movement,
	bool validStart)
{
	CALLED();

	float xdelta = 0;
	float ydelta = 0;

	bigtime_t time = system_time();
	if (fLastEdgeMotion != 0) {
		xdelta = fRestEdgeMotion + kEdgeMotionSpeed *
			float(time - fLastEdgeMotion) / (1000 * 1000);
		fRestEdgeMotion = xdelta - int32(xdelta);
		ydelta = xdelta;
	} else {
		fRestEdgeMotion = 0;
	}

	bool inXEdge = false;
	bool inYEdge = false;

	if (int32(event->xPosition) < fSpecs.areaStartX + fSpecs.edgeMotionWidth) {
		inXEdge = true;
		xdelta *= -1;
	} else if (event->xPosition > uint16(
		fSpecs.areaEndX - fSpecs.edgeMotionWidth)) {
		inXEdge = true;
	}

	if (int32(event->yPosition) < fSpecs.areaStartY + fSpecs.edgeMotionWidth) {
		inYEdge = true;
		ydelta *= -1;
	} else if (event->yPosition > uint16(
		fSpecs.areaEndY - fSpecs.edgeMotionWidth)) {
		inYEdge = true;
	}

	// for a edge motion the drag has to be started in the middle of the pad
	// TODO: this is difficult to understand simplify the code
	if (inXEdge && validStart)
		movement->xdelta = make_small(xdelta);
	if (inYEdge && validStart)
		movement->ydelta = make_small(ydelta);

	if (!inXEdge && !inYEdge)
		fLastEdgeMotion = 0;
	else
		fLastEdgeMotion = time;

	if ((inXEdge || inYEdge) && !validStart)
		return false;

	return true;
}


/*!	If a button has been clicked (movement->buttons must be set accordingly),
	this function updates the fClickCount, as well as the
	\a movement's clicks field.
	Also, it sets the button state from movement->buttons.
*/
void
TouchpadMovement::_UpdateButtons(mouse_movement *movement)
{
	CALLED();

	// set click count correctly according to double click timeout
	if (movement->buttons != 0 && fButtonsState == 0) {
		if (fClickLastTime + click_speed > movement->timestamp)
			fClickCount++;
		else
			fClickCount = 1;

		fClickLastTime = movement->timestamp;
	}

	if (movement->buttons != 0)
		movement->clicks = fClickCount;

	fButtonsState = movement->buttons;
}


void
TouchpadMovement::_NoTouchToMovement(const touchpad_movement *event,
	mouse_movement *movement)
{
	CALLED();

	uint32 buttons = event->buttons;

	if (fMovementStarted)
		TRACE("TouchpadMovement: no touch event\n");

	fScrollingStarted = false;
	fMovementStarted = false;
	fLastEdgeMotion = 0;
	fThreeFingerActive = false;
	fThreeFingerDragging = false;
	fFourFingerActive = false;
	fFourFingerTriggered = false;
	fScrollLockX = 0;
	fScrollLockY = 0;

	// Launch inertial scrolling if fingers just lifted from an active
	// two-finger flick (not a stop-and-lift).
	if (fWasTwoFingerScrolling) {
		fWasTwoFingerScrolling = false;
		if (buttons == 0
			&& (movement->timestamp - fLastScrollTime) < kInertiaFlickWindow
			&& (fabsf(fScrollVelX) >= kInertiaMinLaunchSpeed
				|| fabsf(fScrollVelY) >= kInertiaMinLaunchSpeed)) {
			fInertiaActive = true;
			fLastInertiaTime = movement->timestamp;
			fInertiaAccumX = 0;
			fInertiaAccumY = 0;
		} else {
			_StopInertia();
		}
	}

	if (fInertiaActive && buttons == 0)
		_StepInertia(movement);

	if (fTapdragStarted
		&& (movement->timestamp - fTapTime) < fTapTimeOUT) {
		buttons = kLeftButton;
	}

	// if the movement stopped switch off the tap drag when timeout is expired
	if ((movement->timestamp - fTapTime) > fTapTimeOUT) {
		if (fTapdragStarted)
			TRACE("TouchpadMovement: tap drag gesture timed out\n");
		fTapdragStarted = false;
		fValidEdgeMotion = false;
	}

	if (abs(fTapDeltaX) > 15 || abs(fTapDeltaY) > 15) {
		fTapStarted = false;
		fTapClicks = 0;
		fTapFingers = 0;
	}

	if (fTapStarted && movement->timestamp - fTapTime > fTapMaxDuration) {
		TRACE("TouchpadMovement: touch too long for a tap\n");
		fTapStarted = false;
	}

	if ((fTapStarted || fDoubleClick) && event->buttons == 0) {
		TRACE("TouchpadMovement: tap gesture\n");
		fTapClicks++;

		if (fTapClicks > 1 && fTapFingers < 2) {
			TRACE("TouchpadMovement: empty click\n");
			buttons = kNoButton;
			fTapClicks = 0;
			fDoubleClick = true;
		} else {
			if (fTapFingers == 2) {
				buttons = kRightButton;
				fPendingTapRelease = true;
				fTapClicks = 0;
				fTapdragStarted = false;
			} else if (fTapFingers == 3) {
				buttons = kMiddleButton;
				fPendingTapRelease = true;
				fTapClicks = 0;
				fTapdragStarted = false;
			} else {
				buttons = kLeftButton;
				fTapdragStarted = true;
			}
			fTapStarted = false;
			fDoubleClick = false;
			fTapFingers = 0;
		}
	}

	movement->buttons = buttons;
	_UpdateButtons(movement);
}


void
TouchpadMovement::_MoveToMovement(const touchpad_movement *event, mouse_movement *movement)
{
	CALLED();

	bool isStartOfMovement = false;

	TRACE("TouchpadMovement: movement event\n");
	if (!fMovementStarted) {
		isStartOfMovement = true;
		fMovementStarted = true;
		StartNewMovment();
	}

	GetMovement(event->xPosition, event->yPosition);

	movement->xdelta = make_small(xDelta);
	movement->ydelta = make_small(yDelta);

	// During the staggered lift-off of an active multi-finger tap (one finger
	// lifting slightly before the others), hold the cursor steady while motion
	// stays within the tap drift threshold; deliberate 1-finger movement beyond
	// the threshold cancels the tap and resumes normal cursor motion.
	bool flushTapDelta = false;
	if (fTapStarted && fTapFingers >= 2 && event->buttons == 0
		&& !two_or_more_fingers(event)) {
		fTapDeltaX += movement->xdelta;
		fTapDeltaY += movement->ydelta;
		if (abs(fTapDeltaX) <= 15 && abs(fTapDeltaY) <= 15) {
			movement->xdelta = 0;
			movement->ydelta = 0;
			movement->buttons = kNoButton;
			_UpdateButtons(movement);
			return;
		}
		movement->xdelta = make_small(fTapDeltaX);
		movement->ydelta = make_small(fTapDeltaY);
		fTapDeltaX = 0;
		fTapDeltaY = 0;
		fTapStarted = false;
		fTapFingers = 0;
		fTapClicks = 0;
		flushTapDelta = true;
	}

	// Suppress tiny fingertip-roll deltas during the brief click stabilization
	// window unless the user moves past the breakout threshold (drag).
	if (movement->timestamp < fClickStabilizeUntil) {
		fClickStabilizeAccumX += movement->xdelta;
		fClickStabilizeAccumY += movement->ydelta;
		int32 distSq = fClickStabilizeAccumX * fClickStabilizeAccumX
			+ fClickStabilizeAccumY * fClickStabilizeAccumY;
		if (distSq < kClickStabilizeThresholdSq) {
			movement->xdelta = 0;
			movement->ydelta = 0;
		} else {
			fClickStabilizeUntil = 0;
		}
	}

	// tap gesture
	if (!flushTapDelta) {
		fTapDeltaX += movement->xdelta;
		fTapDeltaY += movement->ydelta;
	}

	if (fTapdragStarted) {
		movement->buttons = kLeftButton;
		movement->clicks = 0;

		if (fSettings.edge_motion & B_EDGE_MOTION_ON_TAP_DRAG
			|| (event->buttons && (fSettings.edge_motion & B_EDGE_MOTION_ON_BUTTON_CLICK_DRAG)))
			fValidEdgeMotion = _EdgeMotion(event, movement, fValidEdgeMotion);
		TRACE("TouchpadMovement: tap drag\n");
	} else {
		if (fSettings.edge_motion & B_EDGE_MOTION_ON_MOVE
			|| (event->buttons && (fSettings.edge_motion & B_EDGE_MOTION_ON_BUTTON_CLICK_MOVE)))
			fValidEdgeMotion = _EdgeMotion(event, movement, fValidEdgeMotion);
		TRACE("TouchpadMovement: movement set buttons\n");
		movement->buttons = event->buttons;
	}

	if (isStartOfMovement)
		_CheckTapStarted(event);

	_UpdateButtons(movement);
}


/*!	Checks if this is a scrolling event or not, and also actually does the
	scrolling work if it is.

	\return \c true if this was a scrolling event, \c false if not.
*/
bool
TouchpadMovement::_CheckScrollingToMovement(const touchpad_movement *event,
	mouse_movement *movement)
{
	CALLED();

	bool isSideScrollingV = false;
	bool isSideScrollingH = false;

	// if a button is pressed don't allow to scroll
	if (event->buttons != 0)
		return false;

	if ((fSpecs.areaEndX - fAreaWidth * fSettings.scroll_rightrange
			< event->xPosition && !fMovementStarted
		&& fSettings.scroll_rightrange > 0.000001)
			|| fSettings.scroll_rightrange > 0.999999) {
		isSideScrollingV = true;
	}

	if ((fSpecs.areaStartY + fAreaHeight * fSettings.scroll_bottomrange
				> event->yPosition && !fMovementStarted
			&& fSettings.scroll_bottomrange > 0.000001)
				|| fSettings.scroll_bottomrange > 0.999999) {
		isSideScrollingH = true;
	}

	if (!isSideScrollingV && !isSideScrollingH) {
		if (!two_or_more_fingers(event)) {
			if (fScrollingStarted) {
				fScrollingStarted = false;
				fWasTwoFingerScrolling = false;
				fScrollLockX = 0;
				fScrollLockY = 0;
				StartNewMovment();
			}

			return false;
		}

		if (!fMovementStarted) {
			fMovementStarted = true;
			StartNewMovment();
			_CheckTapStarted(event);
		}
	}

	bool isTwoFingerScrolling = two_fingers(event)
		&& fSettings.scroll_twofinger;

	if (isTwoFingerScrolling) {
		// two finger scrolling is enabled
		isSideScrollingV = true;
		isSideScrollingH = fSettings.scroll_twofinger_horizontal;
	}

	if (!isSideScrollingV && !isSideScrollingH) {
		fScrollingStarted = false;
		return true;
	}

	TRACE("TouchpadMovement: scroll event\n");

	if (!fScrollingStarted) {
		fScrollingStarted = true;
		fTwoFingerScrollBrokenOut = !isTwoFingerScrolling;
		fScrollStartX = event->xPosition;
		fScrollStartY = event->yPosition;
		fScrollLockX = 0;
		fScrollLockY = 0;
		fScrollVelX = 0;
		fScrollVelY = 0;
		fLastScrollTime = movement->timestamp;
		StartNewMovment();
	}

	// Hold off emitting two-finger scroll ticks until fingers actually move
	// past a small deadzone so stationary 2-finger right-click taps never
	// accidentally scroll or cancel themselves.
	if (isTwoFingerScrolling && !fTwoFingerScrollBrokenOut) {
		int32 dx = abs((int32)event->xPosition - (int32)fScrollStartX);
		int32 dy = abs((int32)event->yPosition - (int32)fScrollStartY);
		if (dx < kTwoFingerScrollDeadzone && dy < kTwoFingerScrollDeadzone) {
			fButtonsState = movement->buttons;
			return true;
		}
		fTwoFingerScrollBrokenOut = true;
		StartNewMovment();
	}

	GetScrolling(event->xPosition, event->yPosition, isTwoFingerScrolling
			? fSettings.scroll_twofinger_natural_scrolling
			: fSettings.scroll_reverse);
	movement->wheel_ydelta = make_small(yDelta);
	movement->wheel_xdelta = make_small(xDelta);

	if (isSideScrollingV && !isSideScrollingH)
		movement->wheel_xdelta = 0;
	else if (isSideScrollingH && !isSideScrollingV)
		movement->wheel_ydelta = 0;

	// Soft axis-lock & velocity tracking for two-finger scrolling
	if (isTwoFingerScrolling) {
		float rawX = isSideScrollingH ? fLastScrollRawX : 0.0f;
		float rawY = isSideScrollingV ? fLastScrollRawY : 0.0f;

		fScrollLockX = fScrollLockX * 0.85f + fabsf(rawX);
		fScrollLockY = fScrollLockY * 0.85f + fabsf(rawY);
		if (fScrollLockY > 2.5f * fScrollLockX + 0.15f) {
			movement->wheel_xdelta = 0;
			rawX = 0.0f;
		} else if (fScrollLockX > 2.5f * fScrollLockY + 0.15f) {
			movement->wheel_ydelta = 0;
			rawY = 0.0f;
		}

		bigtime_t now = movement->timestamp;
		float dt = (now - fLastScrollTime) / 1000000.0f;
		if (dt < 0.004f)
			dt = 0.004f;
		else if (dt > 0.05f)
			dt = 0.05f;

		if (rawX != 0.0f || rawY != 0.0f) {
			float instX = rawX / dt;
			float instY = rawY / dt;
			fScrollVelX = fScrollVelX * 0.65f + instX * 0.35f;
			fScrollVelY = fScrollVelY * 0.65f + instY * 0.35f;
			if (fScrollVelX > kInertiaMaxSpeed)
				fScrollVelX = kInertiaMaxSpeed;
			else if (fScrollVelX < -kInertiaMaxSpeed)
				fScrollVelX = -kInertiaMaxSpeed;
			if (fScrollVelY > kInertiaMaxSpeed)
				fScrollVelY = kInertiaMaxSpeed;
			else if (fScrollVelY < -kInertiaMaxSpeed)
				fScrollVelY = -kInertiaMaxSpeed;
			fLastScrollTime = now;
			fWasTwoFingerScrolling = true;
		}
	}

	if (movement->wheel_xdelta != 0 || movement->wheel_ydelta != 0) {
		fTapStarted = false;
		fTapClicks = 0;
		fTapFingers = 0;
		fTapdragStarted = false;
		fValidEdgeMotion = false;
	}

	fButtonsState = movement->buttons;

	return true;
}


void
TouchpadMovement::_CheckTapStarted(const touchpad_movement *event)
{
	bool tap;
	bigtime_t maxDuration = fTapTimeOUT;
	if (fSpecs.realMaxPressure <= fSpecs.minPressure) {
		// no pressure, see kNoPressureTapBase
		tap = fSettings.tapgesture_sensibility > 0;
		maxDuration = min_c(kNoPressureTapBase
			+ fSettings.tapgesture_sensibility * kNoPressureTapStep,
			kNoPressureTapMax);
	} else {
		// use only a fraction of pressure range, the max pressure seems to be
		// to high
		float pressure = 20 * (event->zPressure - fSpecs.minPressure)
			/ (fSpecs.realMaxPressure - fSpecs.minPressure);
		tap = fSettings.tapgesture_sensibility > 0.
			&& fSettings.tapgesture_sensibility > (20 - pressure);
	}

	if (!fTapStarted && tap) {
		TRACE("TouchpadMovement: tap started\n");
		fTapStarted = true;
		fTapMaxDuration = maxDuration;
		fTapTime = system_time();
		fTapDeltaX = 0;
		fTapDeltaY = 0;
		fTapFingers = 0;

		if (two_fingers(event))
			fTapFingers = 2;
		else if (three_fingers(event))
			fTapFingers = 3;
	}
}
