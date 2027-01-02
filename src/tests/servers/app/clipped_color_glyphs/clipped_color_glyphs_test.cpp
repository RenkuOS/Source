/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file clipped_color_glyphs_test.cpp
	\brief Tests color glyphs (emoji) under ClipToShape() and ClipToPicture().

	A bad app_server draws color glyphs as if there was no such clip.

	An emoji is drawn on white with a clip. It must look like the emoji drawn
	without a clip, blended into white by what the clip lets through. That is
	calculated here, except for the pixels at the edge of the clip, where it is
	taken from a rectangle filled with the same clip.

	The bitmap of an alpha mask only covers the clip shape. With an inverse clip,
	everything outside of that bitmap is visible, and the pixels there must keep
	their own coverage: the transparent ones around an emoji, and those at the
	edge of any other shape, which the last check draws.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run, for example because
	no installed font has a color glyph.
*/


#include <algorithm>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum clip {
	kNoClip,
	kCircle,
	kInverseCircle,
	kHalfPicture,
		// a circle that lets half of the color through
	kEverything
		// a shape larger than the view
};

struct check {
	const char*		name;
	clip			type;
	BPoint			center;
	BPoint			location;
		// of the emoji
	drawing_mode	mode;
	bool			region;
		// use a clipping region as well
};

static const BRect kBounds(0, 0, 159, 159);
static const float kRadius = 45;
static const float kFontSize = 96;
static const char* const kEmoji = "\xf0\x9f\x98\x80";

// The emoji is about 120 pixels wide and 113 high, and starts about 90 above
// its location.
static const BPoint kInside(20, 112);
static const BPoint kPartlyOutside(-40, 62);

static const check kChecks[] = {
	{ "ClipToShape()", kCircle, BPoint(80, 80), kInside, B_OP_OVER, false },
	{ "ClipToShape(), over the edge of the emoji", kCircle, BPoint(130, 120),
		kInside, B_OP_OVER, false },
	{ "ClipToShape(), partly outside of the view", kCircle, BPoint(40, 40),
		kPartlyOutside, B_OP_OVER, false },
	{ "ClipToInverseShape()", kInverseCircle, BPoint(80, 80), kInside,
		B_OP_OVER, false },
	{ "ClipToPicture()", kHalfPicture, BPoint(80, 80), kInside, B_OP_OVER,
		false },
	{ "B_OP_COPY", kCircle, BPoint(80, 80), kInside, B_OP_COPY, false },
	{ "B_CONSTANT_ALPHA", kCircle, BPoint(80, 80), kInside, B_OP_ALPHA, false },
	{ "with a clipping region", kInverseCircle, BPoint(80, 80), kInside,
		B_OP_OVER, true }
};

static const BRect kRegionRects[] = {
	BRect(0, 0, 70, 159),
	BRect(90, 60, 159, 159)
};

// Coverage, mask and blending are each rounded.
static const int32 kTolerance = 8;

// The emoji has more than 5000 of them. The colored edges that subpixel
// anti-aliasing gives to a glyph without color are far fewer.
static const int32 kMinColoredPixels = 3000;

// All of it takes about a second; the rest is for a Raspberry Pi under load.
static const bigtime_t kTimeout = 40 * 1000000LL;

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	printf("%s: ", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	_exit(result);
}


static void
check_server()
{
	if (sServer < 0)
		return;

	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sFailResult, "%s: app_server is gone", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sFailResult, "%s: app_server is in the debugger", sStep);
}


static status_t
watchdog(void*)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (system_time() < deadline) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "%s: not done within %d s", sStep,
		(int)(kTimeout / 1000000));
	return B_OK;
}


/*!	A white bitmap with a view that has a clip. */
class Canvas {
public:
	Canvas(clip type, BPoint center, bool region)
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 255, fBitmap.BitsLength());
		fBitmap.AddChild(fView);

		if (type == kHalfPicture) {
			BPicture picture;
			fView->BeginPicture(&picture);
			fView->SetHighColor(0, 0, 0, 128);
			fView->FillEllipse(center, kRadius, kRadius);
			if (fView->EndPicture() == NULL)
				finish(kCannotRun, "%s: cannot record a picture", sStep);
			fView->ClipToPicture(&picture);
		} else if (type == kEverything) {
			BShape shape;
			shape.MoveTo(BPoint(-10, -10));
			shape.LineTo(BPoint(170, -10));
			shape.LineTo(BPoint(170, 170));
			shape.LineTo(BPoint(-10, 170));
			shape.Close();
			fView->ClipToShape(&shape);
		} else if (type != kNoClip) {
			// Four curves, off by less than 0.02 pixels. Not arcs: app_server
			// makes the mask as large as the points, which must span the circle.
			const float x = center.x;
			const float y = center.y;
			const float r = kRadius;
			const float c = r * 0.5523;
			BShape shape;
			shape.MoveTo(BPoint(x - r, y));
			shape.BezierTo(BPoint(x - r, y - c), BPoint(x - c, y - r),
				BPoint(x, y - r));
			shape.BezierTo(BPoint(x + c, y - r), BPoint(x + r, y - c),
				BPoint(x + r, y));
			shape.BezierTo(BPoint(x + r, y + c), BPoint(x + c, y + r),
				BPoint(x, y + r));
			shape.BezierTo(BPoint(x - c, y + r), BPoint(x - r, y + c),
				BPoint(x - r, y));
			shape.Close();
			if (type == kInverseCircle)
				fView->ClipToInverseShape(&shape);
			else
				fView->ClipToShape(&shape);
		}

		if (region) {
			BRegion clipping;
			clipping.Include(kRegionRects[0]);
			clipping.Include(kRegionRects[1]);
			fView->ConstrainClippingRegion(&clipping);
		}
		fView->SetHighColor(0, 0, 0);
		fView->SetDrawingMode(B_OP_OVER);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void DrawEmoji(BPoint location, drawing_mode mode)
	{
		BFont font(be_plain_font);
		font.SetSize(kFontSize);
		fView->SetFont(&font);
		fView->SetDrawingMode(mode);
		fView->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
		fView->SetHighColor(0, 0, 0, mode == B_OP_ALPHA ? 160 : 255);
		fView->DrawString(kEmoji, location);
		_Sync();
	}

	void Fill()
	{
		fView->FillRect(kBounds);
		_Sync();
	}

	void FillEllipse(BPoint center, float radius)
	{
		fView->FillEllipse(center, radius, radius);
		_Sync();
	}

	const uint8* Pixel(int32 x, int32 y) const
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

private:
	void _Sync()
	{
		fView->Sync();
		check_server();
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


/*!	Returns how much of the color at a pixel the clip lets through, from 0 to
	255, or -1 at its edge.
*/
static int32
opacity_at(const check& which, int32 x, int32 y)
{
	const BPoint point(x, y);
	if (which.region && !kRegionRects[0].Contains(point)
		&& !kRegionRects[1].Contains(point)) {
		return 0;
	}

	const float dx = x - which.center.x;
	const float dy = y - which.center.y;
	const float distance = sqrtf(dx * dx + dy * dy) - kRadius;
	if (fabsf(distance) < 2)
		return -1;
	if (which.type == kInverseCircle)
		return distance < 0 ? 0 : 255;
	if (distance > 0)
		return 0;
	return which.type == kHalfPicture ? 128 : 255;
}


static bool
report(int32 wrong, const char* first)
{
	if (wrong == 0)
		printf("%s: ok\n", sStep);
	else
		printf("%s: %d pixels WRONG, first %s\n", sStep, (int)wrong, first);
	fflush(stdout);
	return wrong == 0;
}


static bool
run_check(const check& which)
{
	sStep = which.name;
	Canvas plain(kNoClip, which.center, false);
	plain.DrawEmoji(which.location, which.mode);
	Canvas filled(which.type, which.center, which.region);
	filled.Fill();
	Canvas clipped(which.type, which.center, which.region);
	clipped.DrawEmoji(which.location, which.mode);

	int32 wrong = 0;
	char first[128] = "";
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			int32 opacity = opacity_at(which, x, y);
			if (opacity < 0)
				opacity = 255 - filled.Pixel(x, y)[1];

			const uint8* source = plain.Pixel(x, y);
			const uint8* pixel = clipped.Pixel(x, y);
			for (int32 i = 0; i < 3; i++) {
				const int32 expected = 255 - (255 - source[i]) * opacity / 255;
				if (abs((int)(pixel[i] - expected)) <= kTolerance)
					continue;
				if (wrong++ == 0) {
					snprintf(first, sizeof(first), "at %d, %d: channel %d is "
						"%d, not %d", (int)x, (int)y, (int)i, pixel[i],
						(int)expected);
				}
				break;
			}
		}
	}
	return report(wrong, first);
}


/*!	Compares a small disc that is outside of an inverse clip with the same disc
	inside of a clip that covers the whole view.
*/
static bool
check_edges()
{
	sStep = "edge of a shape outside of ClipToInverseShape()";
	const BPoint disc(25, 25);
	Canvas reference(kEverything, BPoint(), false);
	reference.FillEllipse(disc, 15);
	Canvas clipped(kInverseCircle, BPoint(110, 110), false);
	clipped.FillEllipse(disc, 15);

	int32 edgePixels = 0;
	int32 wrong = 0;
	char first[128] = "";
	for (int32 y = 0; y < 50; y++) {
		for (int32 x = 0; x < 50; x++) {
			const int32 expected = reference.Pixel(x, y)[1];
			const int32 value = clipped.Pixel(x, y)[1];
			if (expected > 32 && expected < 224)
				edgePixels++;
			if (abs((int)(value - expected)) > kTolerance && wrong++ == 0) {
				snprintf(first, sizeof(first), "at %d, %d: %d, not %d", (int)x,
					(int)y, (int)value, (int)expected);
			}
		}
	}
	if (edgePixels < 20)
		finish(kCannotRun, "%s: the edge is not anti-aliased", sStep);
	return report(wrong, first);
}


//!	The text color is black, so only a color glyph has saturated colors.
static void
require_color_glyph()
{
	Canvas canvas(kNoClip, BPoint(), false);
	canvas.DrawEmoji(kInside, B_OP_OVER);
	int32 colored = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const uint8* pixel = canvas.Pixel(x, y);
			const int32 high = std::max(pixel[0], std::max(pixel[1], pixel[2]));
			const int32 low = std::min(pixel[0], std::min(pixel[1], pixel[2]));
			if (high - low > 100)
				colored++;
		}
	}
	printf("colored pixels of the emoji: %d\n", (int)colored);
	if (colored < kMinColoredPixels) {
		finish(kCannotRun, "no font draws a color glyph (install "
			"noto_emoji_color)");
	}
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ClippedColorGlyphsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	require_color_glyph();

	sFailResult = kFailed;
	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int failed = 0;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}
	if (!check_edges())
		failed++;

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count + 1);
	return kCannotRun;
}
