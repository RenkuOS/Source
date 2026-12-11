/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "WindowLamp.h"

#include <math.h>


// The funnel's tip is this many pixels wide on either side of the point.
static const float kTipHalfWidth = 2.0f;


static inline float
clamp01(float value)
{
	return value < 0 ? 0 : value > 1 ? 1 : value;
}


static inline float
smooth(float value)
{
	value = clamp01(value);
	return value * value * (3 - 2 * value);
}


WindowLamp::WindowLamp()
	:
	fMinimizing(true),
	fStart(0),
	fProgress(0),
	fVertical(true),
	fDirection(1),
	fFarEdge(0),
	fLength(1),
	fDistance(1)
{
}


void
WindowLamp::SetTo(const BRect& frame, BPoint point, bool minimizing,
	bigtime_t time)
{
	fFrame = frame;
	fPoint = point;
	fMinimizing = minimizing;
	fStart = time;

	// The funnel runs the way the point lies from the window's middle,
	// measured in the window's widths and heights.
	const float width = max_c(frame.Width(), 1.0f);
	const float height = max_c(frame.Height(), 1.0f);
	const BPoint middle((frame.left + frame.right) / 2,
		(frame.top + frame.bottom) / 2);
	const float dx = (point.x - middle.x) / width;
	const float dy = (point.y - middle.y) / height;
	fVertical = fabsf(dy) >= fabsf(dx);

	if (fVertical) {
		fDirection = dy >= 0 ? 1 : -1;
		fFarEdge = fDirection > 0 ? frame.top : frame.bottom;
		fLength = height;
		fDistance = (point.y - fFarEdge) * fDirection;
	} else {
		fDirection = dx >= 0 ? 1 : -1;
		fFarEdge = fDirection > 0 ? frame.left : frame.right;
		fLength = width;
		fDistance = (point.x - fFarEdge) * fDirection;
	}
	fDistance = max_c(fDistance, 1.0f);

	SetProgress(minimizing ? 0 : 1);
}


bool
WindowLamp::Step(bigtime_t time)
{
	const float share = clamp01((float)(time - fStart) / kDuration);
	SetProgress(fMinimizing ? share : 1 - share);
	return share < 1;
}


void
WindowLamp::SetProgress(float progress)
{
	fProgress = clamp01(progress);
}


BPoint
WindowLamp::PointAt(float u, float v) const
{
	// The window bends into the funnel first, then slides down it, faster
	// and faster.
	const float bend = smooth(fProgress / 0.4f);
	float slide = clamp01((fProgress - 0.25f) / 0.75f);
	slide *= slide;

	// How far from the far edge along the funnel, and where across it
	float along = fVertical ? v : u;
	const float across = fVertical ? u : v;
	if (fDirection < 0)
		along = 1 - along;

	// Nothing goes past the point, once it slides: when the point is over
	// the window, as its minimize button is, what lies beyond the point
	// stays where it is until then.
	const float limit = fDistance
		+ (1 - slide) * max_c(fLength - fDistance, 0.0f);
	const float travelled = min_c(along * fLength + slide * fDistance, limit);
	const float position = fFarEdge + travelled * fDirection;

	// The funnel narrows from the window's width at its far edge to the tip
	// at the point.
	const float narrowing = bend * smooth(travelled / fDistance);
	const float sideA = fVertical ? fFrame.left : fFrame.top;
	const float sideB = fVertical ? fFrame.right : fFrame.bottom;
	const float tip = fVertical ? fPoint.x : fPoint.y;
	const float from = sideA + (tip - kTipHalfWidth - sideA) * narrowing;
	const float to = sideB + (tip + kTipHalfWidth - sideB) * narrowing;
	const float side = from + (to - from) * across;

	return fVertical ? BPoint(side, position) : BPoint(position, side);
}
