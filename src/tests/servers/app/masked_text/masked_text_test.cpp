/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file masked_text_test.cpp
	\brief Tests text under an alpha mask (ClipToPicture(), ClipToShape()).

	Such text has no subpixel anti-aliasing. If that is on, a bad app_server
	rasterizes the outline of every glyph each time it is drawn, instead of using
	cached glyphs like it does for other text.

	The pixels: text under a mask must be the text without a mask, blended by
	what the mask lets through, which is taken from a rectangle filled under the
	same mask. This compares all colors with the green of the text without a mask:
	FreeType shifts the glyph by a third of a pixel for red and blue, but not for
	green, which has the same coverage as gray text.

	The cost: the same line of text is drawn with and without a mask. Only the
	ratio of both times counts.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run, or it found nothing
	wrong, but subpixel anti-aliasing is off.
*/


#include <algorithm>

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
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum mask {
	kNoMask,
	kOpaque,
	kHalf,
	kSlanted
		// a triangle, with pixels that are partly covered at its edge
};

struct check {
	const char*	name;
	float		size;
	mask		clip;
	float		offset;
		// from whole pixels
	bool		aliased;
};

static const check kChecks[] = {
	{ "opaque mask, size 12", 12, kOpaque, 0, false },
	{ "opaque mask, size 24", 24, kOpaque, 0, false },
	{ "opaque mask, locations between pixels", 12, kOpaque, 0.5, false },
	{ "half transparent mask", 24, kHalf, 0, false },
	{ "edge of a mask", 24, kSlanted, 0, false },
	{ "half transparent mask, ForceFontAliasing()", 24, kHalf, 0, true }
};

// The last two come from fallback fonts, if there are any for them. The glyphs
// are drawn far apart: where glyphs overlap, blending each of them by half is
// not the same as blending the result by half.
static const char* const kGlyphs = "Rgwk&8@\xe4\xb8\xad\xe0\xb8\x81";
static const int32 kGlyphCount = 9;
static const int32 kGlyphDistance = 40;
static const BRect kBounds(0, 0, 379, 47);
static const float kBaseline = 32;

// Coverage, mask and blending are each rounded.
static const int32 kTolerance = 6;

static const char* const kLine = "The quick brown fox jumps over the lazy dog, "
	"0123456789. Sphinx of black quartz, judge my vow!";
static const BRect kLineBounds(0, 0, 1599, 47);
static const int32 kDrawCount = 200;
static const int32 kRunCount = 5;

// Calculated: up to 2 with cached glyphs, 4 and more with outlines.
static const double kMaxRatio = 3;

// All of it takes a few seconds; the rest is for a Raspberry Pi under load.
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


/*!	A white bitmap with a view, and an alpha mask if wanted. */
class Canvas {
public:
	Canvas(BRect bounds, mask clip)
		:
		fBitmap(bounds, B_RGB32, true),
		fView(new BView(bounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 255, fBitmap.BitsLength());
		fBitmap.AddChild(fView);

		if (clip == kSlanted) {
			BShape shape;
			shape.MoveTo(BPoint(0, 0));
			shape.LineTo(BPoint(bounds.right, 0));
			shape.LineTo(BPoint(0, bounds.bottom));
			shape.Close();
			fView->ClipToShape(&shape);
		} else if (clip != kNoMask) {
			BPicture picture;
			fView->BeginPicture(&picture);
			fView->SetHighColor(0, 0, 0, clip == kHalf ? 128 : 255);
			fView->FillRect(bounds);
			if (fView->EndPicture() == NULL)
				finish(kCannotRun, "%s: cannot record a picture", sStep);
			fView->ClipToPicture(&picture);
		}

		fView->SetHighColor(0, 0, 0);
		fView->SetDrawingMode(B_OP_OVER);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void SetFontSize(float size)
	{
		BFont font(be_plain_font);
		font.SetSize(size);
		fView->SetFont(&font);
	}

	void DrawGlyphs(const check& which)
	{
		BPoint locations[kGlyphCount];
		for (int32 i = 0; i < kGlyphCount; i++) {
			locations[i].Set(8 + i * kGlyphDistance + which.offset,
				kBaseline + which.offset);
		}
		SetFontSize(which.size);
		fView->ForceFontAliasing(which.aliased);
		fView->DrawString(kGlyphs, locations, kGlyphCount);
		_Sync();
	}

	void Fill()
	{
		fView->FillRect(fView->Bounds());
		_Sync();
	}

	//!	Returns the time to draw the line of text kDrawCount times.
	bigtime_t MeasureLine()
	{
		// the first one creates the mask and the glyphs
		fView->DrawString(kLine, BPoint(5, kBaseline));
		_Sync();

		const bigtime_t start = system_time();
		for (int32 i = 0; i < kDrawCount; i++)
			fView->DrawString(kLine, BPoint(5, kBaseline));
		fView->Sync();
		const bigtime_t time = system_time() - start;
		check_server();
		return time;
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


static bool
run_check(const check& which)
{
	sStep = which.name;
	Canvas plain(kBounds, kNoMask);
	plain.DrawGlyphs(which);
	Canvas filled(kBounds, which.clip);
	filled.Fill();
	Canvas masked(kBounds, which.clip);
	masked.DrawGlyphs(which);

	int32 textPixels = 0;
	int32 maskPixels = 0;
	int32 wrong = 0;
	int32 largest = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const int32 text = 255 - plain.Pixel(x, y)[1];
			const int32 opacity = 255 - filled.Pixel(x, y)[1];
			if (text > 128)
				textPixels++;
			if (which.clip == kOpaque ? opacity == 255
					: opacity > 32 && opacity < 224) {
				maskPixels++;
			}

			const int32 expected = 255 - text * opacity / 255;
			int32 difference = 0;
			for (int32 i = 0; i < 3; i++) {
				const int32 d = masked.Pixel(x, y)[i] - expected;
				difference = std::max(difference, d < 0 ? -d : d);
			}
			if (difference > kTolerance)
				wrong++;
			largest = std::max(largest, difference);
		}
	}

	if (textPixels < 100)
		finish(kCannotRun, "%s: text without a mask is not drawn", sStep);
	if (maskPixels < 100)
		finish(kCannotRun, "%s: the mask is not as expected", sStep);

	printf("%s: largest difference %d of 255", sStep, (int)largest);
	if (wrong == 0)
		printf(": ok\n");
	else {
		printf(", %d pixels differ by more than %d: WRONG\n", (int)wrong,
			(int)kTolerance);
	}
	fflush(stdout);
	return wrong == 0;
}


static bool
check_cost(float size)
{
	sStep = "cost";
	Canvas plain(kLineBounds, kNoMask);
	plain.SetFontSize(size);
	Canvas masked(kLineBounds, kOpaque);
	masked.SetFontSize(size);

	bigtime_t plainTimes[kRunCount];
	bigtime_t maskedTimes[kRunCount];
	for (int32 i = 0; i < kRunCount; i++) {
		plainTimes[i] = plain.MeasureLine();
		maskedTimes[i] = masked.MeasureLine();
	}
	std::sort(plainTimes, plainTimes + kRunCount);
	std::sort(maskedTimes, maskedTimes + kRunCount);
	const double plainTime = (double)plainTimes[kRunCount / 2] / kDrawCount;
	const double maskedTime = (double)maskedTimes[kRunCount / 2] / kDrawCount;
	if (plainTime <= 0)
		finish(kCannotRun, "drawing takes no time");

	const double ratio = maskedTime / plainTime;
	const bool ok = ratio <= kMaxRatio;
	printf("line of text, size %d, no mask: %.1f us\n", (int)size, plainTime);
	printf("line of text, size %d, mask: %.1f us\n", (int)size, maskedTime);
	printf("cost of the mask, size %d: %.2f times (at most %.1f): %s\n",
		(int)size, ratio, kMaxRatio, ok ? "ok" : "WRONG");
	fflush(stdout);
	return ok;
}


//!	Returns whether text without a mask has colored edges.
static bool
is_subpixel_antialiased()
{
	Canvas canvas(kBounds, kNoMask);
	canvas.DrawGlyphs(kChecks[0]);
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const uint8* pixel = canvas.Pixel(x, y);
			if (abs(pixel[0] - pixel[2]) > 32)
				return true;
		}
	}
	return false;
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
	BApplication app("application/x-vnd.Renku-MaskedTextTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	const bool subpixel = is_subpixel_antialiased();
	printf("subpixel anti-aliasing is %s\n", subpixel ? "on" : "off");

	sFailResult = kFailed;
	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int failed = 0;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}
	if (!check_cost(12))
		failed++;
	if (!check_cost(24))
		failed++;

	if (failed == 0 && !subpixel) {
		finish(kCannotRun, "all ok, but this shows little while subpixel "
			"anti-aliasing is off");
	}
	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count + 2);
	return kCannotRun;
}
