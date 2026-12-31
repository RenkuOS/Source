/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file GradientSpeedTest.cpp
	\brief Prints how long app_server needs to fill shapes with gradients.

	Everything is drawn into a bitmap with B_ALPHA_COMPOSITE, as WebKit does;
	nothing appears on screen. GradientHashTest checks the pixels.

	The only limit is for the radial focus gradient, compared with the diamond
	one of the same run: both compute every pixel and blend the same way.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientDiamond.h>
#include <GradientLinear.h>
#include <GradientRadialFocus.h>
#include <OS.h>
#include <View.h>


static const int32 kFillCount = 300;
static const int32 kRounds = 10;

// The focus gradient needs up to 2.2 times as long as the diamond one (on a
// Raspberry Pi 4), with the focus off the center, too. Solving the quadratic
// equation of AGG for each pixel took 2.8 to 4 times as long.
static const int32 kMaxFocusPercent = 250;
static const int32 kMaxOffCenterPercent = 300;

static const BRect kSquare(10, 10, 109, 109);
static const BRect kSmallSquare(10, 10, 49, 49);
static const BPoint kCenter(60, 60);


/*!	Prints and returns the shortest time of a fill in microseconds, since other
	threads may get in between.
*/
static double
measure(BView* view, const char* name, BGradient& gradient, uint8 alpha,
	bool circle = false)
{
	gradient.AddColor(make_color(250, 30, 60, alpha), 0);
	gradient.AddColor(make_color(20, 90, 240, alpha), 255);

	bigtime_t shortest = B_INFINITE_TIMEOUT;
	for (int32 round = 0; round < kRounds; round++) {
		view->Sync();
		const bigtime_t start = system_time();
		for (int32 i = 0; i < kFillCount; i++) {
			if (circle)
				view->FillEllipse(kSmallSquare, gradient);
			else
				view->FillRect(kSquare, gradient);
		}
		view->Sync();
		const bigtime_t time = system_time() - start;
		shortest = min_c(shortest, time);
	}

	const double perFill = (double)shortest / kFillCount;
	printf("%-32s %8.2f us\n", name, perFill);
	fflush(stdout);
	return perFill;
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.RenkuOS-GradientSpeedTest", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: no connection: %s\n", strerror(status));
		return 2;
	}

	BRect bounds(0, 0, 127, 127);
	BBitmap bitmap(bounds, B_RGBA32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock()) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	BView* view = new BView(bounds, "gradients", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);

	static const struct {
		const char*	name;
		BPoint		end;
		uint8		alpha;
	} kLinear[] = {
		{ "vertical", BPoint(10, 110), 200 },
		{ "horizontal", BPoint(110, 10), 200 },
		{ "diagonal", BPoint(110, 110), 200 },
		{ "diagonal, opaque", BPoint(110, 110), 255 }
	};
	for (size_t i = 0; i < B_COUNT_OF(kLinear); i++) {
		BGradientLinear gradient(BPoint(10, 10), kLinear[i].end);
		measure(view, kLinear[i].name, gradient, kLinear[i].alpha);
	}

	BGradientLinear circle(BPoint(10, 10), BPoint(50, 10));
	measure(view, "horizontal, in a circle", circle, 200, true);
	BGradientRadialFocus smallFocus(BPoint(30, 30), 20, BPoint(30, 30));
	measure(view, "radial focus, in a circle", smallFocus, 200, true);
	BGradientDiamond diamond(kCenter);
	const double diamondTime = measure(view, "diamond", diamond, 200);
	BGradientRadialFocus focus(kCenter, 50, kCenter);
	const double focusTime = measure(view, "radial focus", focus, 200);
	BGradientRadialFocus offCenter(kCenter, 50, BPoint(70, 60));
	const double offCenterTime = measure(view, "radial focus, off center",
		offCenter, 200);
	bitmap.Unlock();

	const bool ok = focusTime * 100 <= diamondTime * kMaxFocusPercent
		&& offCenterTime * 100 <= diamondTime * kMaxOffCenterPercent;
	printf("%s: radial focus takes %.0f %% of diamond (expected at most %d %%),"
		" %.0f %% off center (at most %d %%)\n", ok ? "PASS" : "FAIL",
		focusTime * 100 / diamondTime, (int)kMaxFocusPercent,
		offCenterTime * 100 / diamondTime, (int)kMaxOffCenterPercent);
	return ok ? 0 : 1;
}
