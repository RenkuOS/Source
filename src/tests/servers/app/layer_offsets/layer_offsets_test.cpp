/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file layer_offsets_test.cpp
	\brief Tests that the running app_server draws layers in the right place.

	The bitmap of a layer covers only what is drawn, so it usually starts at an
	offset in the view. The optimized drawing functions of Painter must take that
	into account. Each check draws the same with and without an opaque layer, and
	compares the pixels.

	A bad app_server draws at the coordinates of the view in the bitmap of the
	layer. To keep that within the bitmap, the layer is first filled with a
	background (kLayer), and everything a bad app_server would draw is at
	coordinates smaller than the size of that. Keep this in mind when changing
	the coordinates: anything else can overwrite memory of app_server.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <OS.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum check {
	kHorizontalLine,
	kLowLine,
	kVerticalLine,
	kStrokeRect,
	kGradient,
	kNearest,
	kBilinear,
	kOverlayFill,
	kOverlayBilinear,
	kCheckCount
};

static const char* const kNames[kCheckCount] = {
	"horizontal line",
	"horizontal line below the height of the layer",
	"vertical line",
	"stroked rect",
	"vertical gradient",
	"scaled bitmap, nearest neighbor",
	"scaled bitmap, bilinear",
	"overlay fill",
	"scaled bitmap, bilinear overlay"
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBounds(0, 0, 127, 127);

// The layer's bitmap has at least 100x100 pixels, starting at (24, 12).
static const BRect kLayer(24, 12, 123, 111);

// Not drawn over by any check, not even in the wrong place.
static const BRect kHole(24, 12, 27, 15);
static const BRect kMarker(2, 2, 5, 5);

static const rgb_color kBackground = { 0, 160, 0, 255 };
static const rgb_color kTransparent = { 0, 0, 0, 0 };
static const rgb_color kRed = { 255, 0, 0, 255 };
static const rgb_color kBlue = { 0, 0, 255, 255 };
static const rgb_color kHalfRed = { 255, 0, 0, 128 };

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


/*!	A white bitmap to draw a check into, with or without a layer. */
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 0xff, fBitmap.BitsLength());
		fView->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(fView);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void Draw(check which, const BBitmap& source, bool layer)
	{
		const bool overlay = which == kOverlayFill || which == kOverlayBilinear;
		if (overlay) {
			fView->SetDrawingMode(B_OP_ALPHA);
			fView->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
			fView->PushState();
			fView->PushState();
		} else {
			// libbe only sends the mode below if it is another one.
			fView->SetDrawingMode(B_OP_OVER);
		}

		if (layer)
			fView->BeginLayer(255);

		// Layers start with B_OP_ALPHA and B_ALPHA_COMPOSITE.
		fView->SetDrawingMode(B_OP_COPY);
		fView->SetHighColor(kBackground);
		fView->FillRect(kLayer);
		if (layer) {
			fView->SetHighColor(kTransparent);
			fView->FillRect(kHole);
		}

		// Layers don't record the blending mode. But the state is popped again
		// when the layer is drawn, back to the first one from above.
		if (overlay)
			fView->PopState();

		_DrawCheck(which, source);

		if (layer) {
			if (Pixel(kLayer.left + 50, kLayer.top + 50) != 0xffffff)
				finish(kCannotRun, "%s: the layer is not recorded", sStep);
			fView->EndLayer();
		}

		// Shows the drawing mode app_server is in now.
		fView->SetHighColor(kHalfRed);
		fView->FillRect(kMarker);
		fView->Sync();
		check_server();
	}

	uint32 Pixel(int32 x, int32 y) const
	{
		fView->Sync();
		return RawPixel(x, y);
	}

	uint32 RawPixel(int32 x, int32 y) const
	{
		const uint8* row = (const uint8*)fBitmap.Bits()
			+ y * fBitmap.BytesPerRow();
		return ((const uint32*)row)[x] & 0xffffff;
	}

private:
	/*!	Draws only at coordinates from (28, 16) up to (99, 99), see above. The
		exception is kLowLine, which a bad app_server doesn't draw at all.
	*/
	void _DrawCheck(check which, const BBitmap& source)
	{
		const BRect rect(30, 20, 89, 93);
		fView->SetHighColor(kRed);

		switch (which) {
			case kHorizontalLine:
				fView->StrokeLine(BPoint(30, 40), BPoint(90, 40));
				break;
			case kLowLine:
				fView->StrokeLine(BPoint(30, 107), BPoint(90, 107));
				break;
			case kVerticalLine:
				fView->StrokeLine(BPoint(40, 20), BPoint(40, 95));
				break;
			case kStrokeRect:
				fView->StrokeRect(rect);
				break;
			case kGradient:
			{
				BGradientLinear gradient(0, rect.top, 0, rect.bottom);
				gradient.AddColor(kRed, 0);
				gradient.AddColor(kBlue, 255);
				fView->FillRect(rect, gradient);
				break;
			}
			case kNearest:
				fView->DrawBitmapAsync(&source, source.Bounds(), rect, 0);
				break;
			case kBilinear:
			case kOverlayBilinear:
				fView->DrawBitmapAsync(&source, source.Bounds(), rect,
					B_FILTER_BITMAP_BILINEAR);
				break;
			case kOverlayFill:
				fView->SetHighColor(kHalfRed);
				fView->FillRect(rect);
				break;
			default:
				break;
		}
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


static bool
run_check(check which, const BBitmap& source)
{
	sStep = kNames[which];
	Canvas expected;
	expected.Draw(which, source, false);
	Canvas layered;
	layered.Draw(which, source, true);

	// A transparent color replaces the background only with B_OP_COPY.
	if (layered.RawPixel(kHole.left, kHole.top) != 0xffffff
		|| layered.RawPixel(kHole.right + 1, kHole.top)
			!= expected.RawPixel(kHole.right + 1, kHole.top)) {
		finish(kCannotRun, "%s: the layer is not drawn with B_OP_COPY", sStep);
	}
	if (layered.RawPixel(kMarker.left, kMarker.top)
			!= expected.RawPixel(kMarker.left, kMarker.top)) {
		finish(kCannotRun, "%s: the layer left another drawing mode", sStep);
	}

	const uint32 background = expected.RawPixel(kHole.left, kHole.top);
	int32 drawn = 0;
	int32 wrong = 0;
	int32 firstX = -1;
	int32 firstY = -1;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			if (kHole.Contains(BPoint(x, y)))
				continue;
			const uint32 pixel = expected.RawPixel(x, y);
			if (kLayer.Contains(BPoint(x, y)) && pixel != background)
				drawn++;
			if (layered.RawPixel(x, y) != pixel) {
				if (wrong++ == 0) {
					firstX = x;
					firstY = y;
				}
			}
		}
	}
	if (drawn == 0)
		finish(kCannotRun, "%s: not drawn without a layer either", sStep);

	printf("%s: %d pixels drawn, %d differ in a layer", sStep, (int)drawn,
		(int)wrong);
	if (wrong != 0) {
		printf(", the first at (%d, %d): %06x instead of %06x", (int)firstX,
			(int)firstY, (unsigned)layered.RawPixel(firstX, firstY),
			(unsigned)expected.RawPixel(firstX, firstY));
	}
	printf(": %s\n", wrong == 0 ? "ok" : "WRONG");
	fflush(stdout);
	return wrong == 0;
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
	BApplication app("application/x-vnd.Renku-LayerOffsetsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	BBitmap source(BRect(0, 0, 15, 15), B_RGBA32);
	if (source.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	for (int32 y = 0; y < 16; y++) {
		uint8* pixel = (uint8*)source.Bits() + y * source.BytesPerRow();
		for (int32 x = 0; x < 16; x++, pixel += 4) {
			pixel[0] = 255 - x * 8;
			pixel[1] = 0;
			pixel[2] = y * 16;
			pixel[3] = 255;
		}
	}

	sFailResult = kFailed;
	int failed = 0;
	for (int32 i = 0; i < kCheckCount; i++) {
		if (!run_check((check)i, source))
			failed++;
	}

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)kCheckCount);
	return kCannotRun;
}
