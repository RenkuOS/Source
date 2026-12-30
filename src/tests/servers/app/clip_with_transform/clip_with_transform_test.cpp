/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file clip_with_transform_test.cpp
	\brief Tests that clips are where the same rect or shape would be filled.

	Each check fills a rect or a shape with an origin, scale or transform in
	effect, and then clips to the same and fills everything. Except at the edge,
	both must give the same picture.

	Without the fix, clipping to a shape ignores the origin and scale, as does
	clipping to a rect that is rotated, or scaled and moved by a transform.
	Mirrored rects clip everything or nothing. Rects in a picture or with only
	an origin or scale, and mirrored shapes, also pass without it.

	Everything is drawn into a bitmap, nothing appears on screen.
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
struct place {
	const char*	name;
	BPoint		origin;
	float		scale;
	double		scaleX, scaleY, degrees, x, y;
};
static const place kPlaces[] = {
	{ "origin", BPoint(60, 30), 1, 1, 1, 0, 0, 0 },
	{ "scale", BPoint(0, 0), 2, 1, 1, 0, 0, 0 },
	{ "origin and scale", BPoint(40, 20), 2, 1, 1, 0, 0, 0 },
	{ "origin and rotation", BPoint(70, 20), 1, 1, 1, 40, 0, 0 },
	{ "mirrored in x", BPoint(0, 0), 1, -1, 1, 0, 130, 0 },
	{ "mirrored in y", BPoint(0, 0), 1, 1, -1, 0, 0, 100 },
	{ "scale and translation", BPoint(0, 0), 2, 1, 1, 0, 40, 20 },
	{ "pushed states", BPoint(40, 20), 2, 1, 1, 20, 0, 0 },
	{ "picture drawn at an offset", BPoint(0, 0), 1, 1, 1, 0, 0, 0 }
};
static const int32 kPushedStates = 7, kInPicture = 8, kPlaceCount = 9;
static const place kPushed = { NULL, BPoint(10, 5), 0.75, 1, 1, 0, 10, -10 };

static const int32 kWidth = 160, kHeight = 120;
static const int32 kAllowedPixels = 8, kMinPixels = 400;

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
	for (int32 i = 0; i < 300; i++) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


static void
prepare(const place& where)
{
	BAffineTransform transform;
	transform.ScaleBy(where.scaleX, where.scaleY);
	transform.RotateBy(where.degrees * M_PI / 180);
	transform.TranslateBy(where.x, where.y);

	sView->PushState();
	sView->SetOrigin(where.origin);
	sView->SetScale(where.scale);
	sView->SetTransform(transform);
}


static void
draw_contents(bool isShape, bool inverse, bool useClip)
{
	const BRect rect(6, 4, 44, 30);
	const BPoint points[] = { BPoint(4, 4), BPoint(50, 12), BPoint(20, 40) };
	if (useClip) {
		BShape shape;
		shape.MoveTo(points[0]);
		shape.LineTo(points[1]);
		shape.LineTo(points[2]);
		if (isShape)
			inverse ? sView->ClipToInverseShape(&shape)
				: sView->ClipToShape(&shape);
		else
			inverse ? sView->ClipToInverseRect(rect) : sView->ClipToRect(rect);
		sView->FillRect(BRect(-500, -500, 500, 500));
	} else if (isShape)
		sView->FillPolygon(points, 3);
	else
		sView->FillRect(rect);
}


/*!	Draws in black on white, or the other way round to fill what an inverse clip
	leaves out, and returns the green values in \a pixels.
*/
static void
draw(int32 clip, int32 where, bool useClip, uint8 pixels[kHeight][kWidth])
{
	const bool inverse = clip % 2 != 0;
	const uint8 color = inverse && !useClip ? 255 : 0;
	memset(sBitmap->Bits(), color ^ 255, sBitmap->BitsLength());
	sView->SetHighColor(color, color, color);
	prepare(kPlaces[where]);
	if (where == kPushedStates)
		prepare(kPushed);

	BPicture* picture = NULL;
	if (where == kInPicture)
		sView->BeginPicture(new BPicture);
	draw_contents(clip >= 2, inverse, useClip);
	if (where == kInPicture) {
		picture = sView->EndPicture();
		sView->DrawPicture(picture, BPoint(60, 30));
	}
	if (where == kPushedStates)
		sView->PopState();
	sView->PopState();
	sView->Sync();
	delete picture;
	check_server();

	// The rows of a 32 bit bitmap have no padding.
	const uint8* bits = (const uint8*)sBitmap->Bits();
	for (int32 i = 0; i < kWidth * kHeight; i++)
		pixels[i / kWidth][i % kWidth] = bits[i * 4 + 1];
}


static void
run_check(int32 clip, int32 where)
{
	static uint8 filled[kHeight][kWidth], clipped[kHeight][kWidth];

	snprintf(sStep, sizeof(sStep), "%s, %s%s", kPlaces[where].name,
		clip % 2 != 0 ? "inverse " : "", clip >= 2 ? "shape" : "rect");
	draw(clip, where, false, filled);
	draw(clip, where, true, clipped);

	int32 black = 0, white = 0, wrong = 0;
	for (int32 y = 1; y < kHeight - 1; y++) {
		for (int32 x = 1; x < kWidth - 1; x++) {
			// Leave out the edge, where not all pixels around are the same.
			int32 sum = 0;
			for (int32 i = 0; i < 9; i++)
				sum += filled[y - 1 + i / 3][x - 1 + i % 3];
			black += sum == 0;
			white += sum == 9 * 255;
			if ((sum == 0 || sum == 9 * 255)
				&& abs(filled[y][x] - clipped[y][x]) > 64)
				wrong++;
		}
	}

	if (black < kMinPixels || white < kMinPixels)
		finish(kCannotRun, "not filled");
	sFailed += wrong > kAllowedPixels;
	printf("%s: %s, %d pixels wrong\n", sStep,
		wrong > kAllowedPixels ? "WRONG" : "ok", (int)wrong);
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
	BApplication app("application/x-vnd.Renku-ClipWithTransformTest", &status);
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
	for (int32 i = 0; i < kPlaceCount * 4; i++)
		run_check(i % 4, i / 4);
	strcpy(sStep, "all checks");
	finish(sFailed == 0 ? kPassed : kFailed, "done");
	return kCannotRun;
}
