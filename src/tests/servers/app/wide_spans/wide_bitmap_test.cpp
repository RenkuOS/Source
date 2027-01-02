/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file wide_bitmap_test.cpp
	\brief Tests that shapes are drawn over the whole width of wide bitmaps.

	Draws only what an app_server with the fault draws wrong, but survives. With
	"--all", it also draws the widths that crash such an app_server, and with it
	the desktop.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum { kPolygon, kGradient, kClipped, kWayCount };

static const char* const kWays[] = { "polygon", "gradient", "clipped" };
static const int32 kHeight = 4;
static team_id sServer = -1;


//!	Exits at once, also while libbe waits for app_server.
static void
finish(int result, const char* message)
{
	const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kResults[result], message);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	team_info info;
	int32 i = 0;
	while (i++ < 600 && get_team_info(sServer, &info) == B_OK
		&& info.debugger_nub_thread < 0)
		snooze(100000);
	finish(kFailed, i > 600 ? "timeout" : "app_server crashed");
	return B_OK;
}


/*!	Draws in black on white: everything, or with \a slope only what is below the
	line from the left top to the right bottom. Returns whether all pixels are
	as dark as the part of them that is covered.
*/
static bool
check(int32 width, int way, bool slope)
{
	BBitmap bitmap(BRect(0, 0, width - 1, kHeight - 1),
		B_BITMAP_ACCEPTS_VIEWS, B_RGB32);
	BView* view = new BView(bitmap.Bounds(), "view", B_FOLLOW_NONE,
		B_SUBPIXEL_PRECISE);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "no bitmap");
	bitmap.AddChild(view);
	memset(bitmap.Bits(), 0xff, bitmap.BitsLength());

	const BPoint points[] = { BPoint(0, 0),
		BPoint(width, slope ? kHeight : 0), BPoint(width, kHeight),
		BPoint(0, kHeight) };
	if (way == kClipped) {
		BShape shape;
		shape.MoveTo(points[0]);
		for (int32 i = 1; i < 4; i++)
			shape.LineTo(points[i]);
		shape.Close();
		view->ClipToShape(&shape);
		view->FillRect(view->Bounds());
	} else if (way == kGradient) {
		BGradientLinear black(0, 0, width, 0);
		black.AddColor(make_color(0, 0, 0), 0);
		black.AddColor(make_color(0, 0, 0), 255);
		view->FillPolygon(points, 4, black);
	} else
		view->FillPolygon(points, 4);
	view->Sync();

	int32 wrong = 0;
	for (int32 i = 0; i < width * kHeight; i++) {
		const double line = slope ? (i % width + 0.5) * kHeight / width : 0;
		const double covered = max_c(0, min_c(1, i / width + 1 - line));
		const uint8 green = ((const uint32*)bitmap.Bits())[i] >> 8;
		if (fabs(green - 255 * (1 - covered)) > 8)
			wrong++;
	}
	bitmap.Unlock();

	printf("%" B_PRId32 " pixels wide, %s%s: %s, %" B_PRId32 " of %" B_PRId32
		" pixels wrong\n", width, kWays[way], slope ? " with a slope" : "",
		wrong == 0 ? "ok" : "WRONG", wrong, width * kHeight);
	fflush(stdout);
	return wrong == 0;
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.Renku-WideBitmapTest");
	sServer = BPrivate::AppServerLink().TargetTeam();
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	// Lengths were kept in 16 bits: of 65636 pixels, 100 were left.
	bool passed = true;
	for (int way = 0; way < kWayCount; way++) {
		passed &= check(6000, way, false);
		passed &= check(6000, way, true);
		passed &= check(65636, way, false);
	}

	if (argc > 1 && strcmp(argv[1], "--all") == 0) {
		const int32 kWidths[] = { 10922, 10923, 12000, 32768, 40000, 65636,
			1000000 };
		for (int32 i = 0; i < 7 * kWayCount; i++) {
			passed &= check(kWidths[i / kWayCount], i % kWayCount, false);
			passed &= check(kWidths[i / kWayCount], i % kWayCount, true);
		}
	}

	finish(passed ? kPassed : kFailed, "done");
}
