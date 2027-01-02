/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file copy_bitmap_soft_clip_test.cpp
	\brief Tests that a clip is as soft for bitmaps as for anything else.

	Clips to a picture that is half transparent, and to a round shape, whose
	edge is. Then the same color is drawn in B_OP_COPY with FillRect(), as a
	bitmap at its own size, and as a scaled bitmap. All must look the same.

	Everything is drawn into a bitmap, nothing appears on screen.
	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum { kFillRect, kUnscaled, kScaled };

static const int32 kSize = 64;
static const uint32 kBackground = 0xff102030, kColor = 0xffe0a070;
static const int kTolerance = 2;
	// for rounding, each channel

static team_id sServer = -1;


//!	Exits at once: a regular exit could block while libbe waits for app_server.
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
	// By default, debug_server keeps a crashed app_server in a debugger.
	team_info info;
	int32 i = 0;
	while (i < 300 && get_team_info(sServer, &info) == B_OK
		&& info.debugger_nub_thread < 0) {
		snooze(100000);
		i++;
	}
	finish(kFailed, i == 300 ? "timeout" : "app_server crashed");
	return B_OK;
}


static void
fill(BBitmap* bitmap, uint32 color)
{
	// The rows of a 32 bit bitmap have no padding.
	for (int32 i = 0; i < bitmap->BitsLength() / 4; i++)
		((uint32*)bitmap->Bits())[i] = color;
}


//!	One half is half transparent, a quarter opaque, and a quarter empty.
static void
clip_to_picture(BView* view)
{
	view->PushState();
	view->BeginPicture(new BPicture);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->SetHighColor(0, 0, 0, 128);
	view->FillRect(BRect(0, 0, kSize / 2 - 1, kSize - 1));
	view->SetHighColor(0, 0, 0, 255);
	view->FillRect(BRect(kSize / 2, 0, kSize * 3 / 4 - 1, kSize - 1));
	BPicture* picture = view->EndPicture();
	view->PopState();
	view->ClipToPicture(picture);
	delete picture;
}


static void
clip_to_circle(BView* view)
{
	const float r = 28, c = r * 0.5523f, m = kSize / 2;
	BPoint curves[4][3] = {
		{ BPoint(m + r, m + c), BPoint(m + c, m + r), BPoint(m, m + r) },
		{ BPoint(m - c, m + r), BPoint(m - r, m + c), BPoint(m - r, m) },
		{ BPoint(m - r, m - c), BPoint(m - c, m - r), BPoint(m, m - r) },
		{ BPoint(m + c, m - r), BPoint(m + r, m - c), BPoint(m + r, m) }
	};
	BShape shape;
	shape.MoveTo(BPoint(m + r, m));
	for (int32 i = 0; i < 4; i++)
		shape.BezierTo(curves[i]);
	shape.Close();
	view->ClipToShape(&shape);
}


//!	Returns how many pixels of \a a and \a b differ.
static int32
count_different(const BBitmap& a, const BBitmap& b)
{
	int32 count = 0;
	for (int32 i = 0; i < a.BitsLength(); i += 4) {
		const uint8* p = (const uint8*)a.Bits() + i;
		const uint8* q = (const uint8*)b.Bits() + i;
		count += abs(p[0] - q[0]) > kTolerance || abs(p[1] - q[1]) > kTolerance
			|| abs(p[2] - q[2]) > kTolerance;
	}
	return count;
}


int
main()
{
	BApplication app("application/x-vnd.Renku-CopyBitmapSoftClipTest");
	sServer = BPrivate::AppServerLink().TargetTeam();
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap target(bounds, B_RGBA32, true);
	BBitmap filled(bounds, B_RGBA32);
	BBitmap bitmap(bounds, B_RGBA32);
	BBitmap smallBitmap(BRect(0, 0, kSize / 2 - 1, kSize / 2 - 1), B_RGBA32);
	if (target.InitCheck() != B_OK || filled.InitCheck() != B_OK
		|| bitmap.InitCheck() != B_OK || smallBitmap.InitCheck() != B_OK
		|| !target.Lock())
		finish(kCannotRun, "cannot create the bitmaps");
	fill(&bitmap, kColor);
	fill(&smallBitmap, kColor);
	BView* view = new BView(bounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	target.AddChild(view);

	const char* const kNames[] = { "FillRect", "unscaled bitmap",
		"scaled bitmap" };
	int result = kPassed;
	for (int32 i = 0; i < 6; i++) {
		const bool circle = i >= 3;
		fill(&target, kBackground);
		view->PushState();
		circle ? clip_to_circle(view) : clip_to_picture(view);
		view->SetDrawingMode(B_OP_COPY);
		view->SetHighColor(kColor >> 16 & 255, kColor >> 8 & 255, kColor & 255);
		if (i % 3 == kFillRect)
			view->FillRect(bounds);
		else if (i % 3 == kUnscaled)
			view->DrawBitmap(&bitmap, B_ORIGIN);
		else
			view->DrawBitmap(&smallBitmap, bounds);
		view->PopState();
		view->Sync();

		if (i % 3 == kFillRect) {
			// Everything is compared to this. It has to have all three kinds
			// of pixels: drawn, not drawn, and in between.
			memcpy(filled.Bits(), target.Bits(), target.BitsLength());
			const int32 notColor = count_different(filled, bitmap);
			fill(&target, kBackground);
			const int32 notBackground = count_different(filled, target);
			const int32 all = kSize * kSize;
			if (notColor == all || notBackground == all
				|| notColor + notBackground < all + 50)
				finish(kCannotRun, "the clip is not soft");
			continue;
		}
		const int32 different = count_different(filled, target);
		printf("%s, %s: %s, %d pixels differ from %s\n",
			circle ? "round shape" : "picture", kNames[i % 3],
			different == 0 ? "ok" : "WRONG", (int)different, kNames[kFillRect]);
		result = different == 0 ? result : kFailed;
	}

	// A transparent bitmap makes the half transparent part half transparent.
	fill(&target, kBackground);
	fill(&bitmap, 0);
	view->PushState();
	clip_to_picture(view);
	view->SetDrawingMode(B_OP_COPY);
	view->DrawBitmap(&bitmap, B_ORIGIN);
	view->PopState();
	view->Sync();
	const int alpha = ((const uint8*)target.Bits())[3];
	const bool ok = abs(alpha - 127) <= kTolerance;
	printf("transparent bitmap: %s, alpha %d\n", ok ? "ok" : "WRONG", alpha);
	finish(ok ? result : kFailed, "done");
	return kCannotRun;
}
