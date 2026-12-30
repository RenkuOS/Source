/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file clip_shape_arcs_test.cpp
	\brief Tests ClipToShape() and ClipToInverseShape() with arcs.

	Each check fills a shape, and then clips to the same shape and fills
	everything. Except at the edge, both must give the same picture.

	Without the fix, all checks fail: the clipping mask ends at the outermost
	point of the shape, but all arcs here reach further. In the transformed
	view, radii and angles are also transformed as if they were points.

	Everything is drawn into a bitmap, nothing appears on screen. A bad
	app_server only gets pixels wrong.
	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum { kPlainView, kTransformedView, kPicture };

static const char* const kPlaces[] = { "", " in a transformed view",
	" in a picture" };
static const char* const kShapes[] = { "circle", "ellipse arc with an angle",
	"small clockwise arc", "small counterclockwise arc",
	"large clockwise arc", "large counterclockwise arc" };
static const int32 kShapeCount = 6;

static const bigtime_t kTimeout = 30 * 1000000LL;
static const int32 kWidth = 160, kHeight = 120;

// The bugs tested here each cost more than 50 pixels.
static const int32 kAllowedPixels = 8;
static const int32 kMinPixels = 500;

static team_id sServer = -1;
static char sStep[128] = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static BBitmap* sBitmap;
static BView* sView;
static int sFailed;


//!	Exits at once: a regular exit could block while libbe waits for app_server.
static void
finish(int result, const char* reason)
{
	// The watchdog and the main thread may both get here.
	while (atomic_add(&sFinished, 1) != 0)
		snooze(1000000);

	printf("%s: %s: %s\n", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN", sStep, reason);
	fflush(stdout);
	_exit(result);
}


static void
check_server()
{
	// By default, debug_server keeps a crashed app_server in a debugger.
	team_info info;
	if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0))
		finish(sFailResult, "app_server crashed");
}


static status_t
watchdog(void*)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (system_time() < deadline) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


static void
make_shape(int32 which, BShape& shape)
{
	if (which == 0) {
		// two half arcs
		shape.MoveTo(BPoint(50, 60));
		shape.ArcTo(30, 30, 0, false, true, BPoint(110, 60));
		shape.ArcTo(30, 30, 0, false, true, BPoint(50, 60));
	} else if (which == 1) {
		shape.MoveTo(BPoint(50, 45));
		shape.ArcTo(40, 20, 0.5, true, true, BPoint(90, 50));
	} else {
		shape.MoveTo(BPoint(60, 30));
		shape.ArcTo(28.5, 28.5, 0, which >= 4, which % 2 != 0,
			BPoint(100, 70));
	}
	shape.Close();
}


/*!	Draws the shape in black on white, or the other way round if \a inverse, and
	returns the green values in \a pixels.
*/
static void
draw(int32 which, int32 place, bool inverse, bool clip,
	uint8 pixels[kHeight][kWidth])
{
	const bool blackBackground = inverse && !clip;
	memset(sBitmap->Bits(), blackBackground ? 0 : 255, sBitmap->BitsLength());

	BShape shape;
	make_shape(which, shape);

	sView->PushState();
	sView->SetHighColor(blackBackground ? make_color(255, 255, 255)
		: make_color(0, 0, 0));
	if (place == kTransformedView) {
		BAffineTransform transform;
		transform.ScaleBy(1.25);
		transform.RotateBy(20 * M_PI / 180);
		transform.TranslateBy(20, -25);
		sView->SetTransform(transform);
	}

	BPicture* picture = NULL;
	if (clip) {
		if (place == kPicture)
			sView->BeginPicture(new BPicture);
		if (inverse)
			sView->ClipToInverseShape(&shape);
		else
			sView->ClipToShape(&shape);
		sView->FillRect(BRect(-500, -500, 500, 500));
		if (place == kPicture) {
			picture = sView->EndPicture();
			if (picture == NULL)
				finish(kCannotRun, "cannot record a picture");
			sView->DrawPicture(picture, B_ORIGIN);
		}
	} else
		sView->FillShape(&shape);
	sView->PopState();
	sView->Sync();
	delete picture;
	check_server();

	const uint8* bits = (const uint8*)sBitmap->Bits();
	for (int32 i = 0; i < kWidth * kHeight; i++) {
		pixels[i / kWidth][i % kWidth] = bits[i / kWidth
			* sBitmap->BytesPerRow() + i % kWidth * 4 + 1];
	}
}


static void
run_check(int32 which, int32 place, bool inverse)
{
	static uint8 filled[kHeight][kWidth], clipped[kHeight][kWidth];

	snprintf(sStep, sizeof(sStep), "%s%s%s", inverse ? "inverse " : "",
		kShapes[which], kPlaces[place]);
	draw(which, place, inverse, false, filled);
	draw(which, place, inverse, true, clipped);

	int32 black = 0, white = 0, wrong = 0;
	for (int32 y = 1; y < kHeight - 1; y++) {
		for (int32 x = 1; x < kWidth - 1; x++) {
			// Leave out the edge, where not all pixels around are the same.
			int32 sum = 0;
			for (int32 i = 0; i < 9; i++)
				sum += filled[y - 1 + i / 3][x - 1 + i % 3];
			if (sum == 0)
				black++;
			else if (sum == 9 * 255)
				white++;
			else
				continue;
			if (abs(filled[y][x] - clipped[y][x]) > 64 && wrong++ == 0)
				printf("%s: first wrong at (%d, %d)\n", sStep, (int)x, (int)y);
		}
	}

	if (black < kMinPixels || white < kMinPixels)
		finish(kCannotRun, "the shape is not filled");
	const bool failed = wrong > kAllowedPixels;
	sFailed += failed;
	printf("%s: %s, %d pixels wrong\n", sStep, failed ? "WRONG" : "ok",
		(int)wrong);
	fflush(stdout);
}


int
main()
{
	if (resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
			NULL)) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ClipShapeArcsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect to app_server");
	sServer = BPrivate::AppServerLink().TargetTeam();
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	const BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	sBitmap = new BBitmap(bounds, B_RGBA32, true);
	if (sBitmap->InitCheck() != B_OK || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(bounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);

	sFailResult = kFailed;
	for (int32 i = 0; i < kShapeCount * 4; i++)
		run_check(i / 4, i % 2, i % 4 >= 2);
	run_check(0, kPicture, false);
	run_check(0, kPicture, true);
	strcpy(sStep, "all checks");
	finish(sFailed == 0 ? kPassed : kFailed, "done");
	return kCannotRun;
}
