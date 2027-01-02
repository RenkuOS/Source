/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file drawing_size_checks_test.cpp
	\brief Tests that the running app_server survives extreme drawing sizes.

	Usage: drawing_size_checks_test [check]; without an argument, all run.

	All checks but layer crash a bad app_server: there, run them one at a
	time, and restart app_server after each. They are made to overrun only its
	stack: app_server also has the registers of the graphics card mapped, and
	writing there can reset the machine. Keep that in mind when changing sizes.

	- \c region fills a region with a vertical gradient. Only one of its
	  rectangles is visible, the others are below the bitmap.
	- \c gradient, \c nearest and \c bilinear fill a very tall bitmap.
	- \c over, \c composite and \c copy draw very wide rows, the last two
	  through an alpha mask.
	- \c layer draws into a layer so wide that the length of its rows
	  overflows. It must not be allocated with the short rows that result.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <OS.h>
#include <Region.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const int32 kSmallSize = 64;

// The size of the arrays app_server needs for the tall and wide bitmaps. A
// window thread has a stack of 256 KiB, with 16 KiB of guard pages below. It
// has used more than 4 KiB when it draws (the largest buffer in
// ServerWindow::_DispatchViewDrawingMessage() alone has that size), so an array
// on the stack starts in the guard pages, and the first access to it crashes.
// A larger one could start in whatever is mapped below them.
static const int32 kArrayBytes = 252 * 1024;

// A check takes well below a second, a few on a Raspberry Pi under load.
static const bigtime_t kCheckTimeout = 20 * 1000000LL;

static const rgb_color kWhite = { 255, 255, 255, 255 };
static const rgb_color kRed = { 255, 0, 0, 255 };
static const rgb_color kGreen = { 0, 255, 0, 255 };

static team_id sServer = -1;
static const char* volatile sCheck = "setup";
static volatile int sFailResult = kCannotRun;
static int64 sDeadline;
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
	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sFailResult, "%s: app_server is gone", sCheck);
	if (info.debugger_nub_thread >= 0)
		finish(sFailResult, "%s: app_server is in the debugger", sCheck);
}


static status_t
watchdog(void*)
{
	while (true) {
		snooze(100000);
		check_server();
		if (system_time() > atomic_get64(&sDeadline)) {
			finish(sFailResult, "%s: no answer from app_server within %d s",
				sCheck, (int)(kCheckTimeout / 1000000));
		}
	}
	return B_OK;
}


/*!	A white bitmap with a view to draw into, locked while it exists. */
class Canvas {
public:
	Canvas(int32 width, int32 height)
		:
		fBitmap(BRect(0, 0, width - 1, height - 1), B_RGB32, true),
		fView(new BView(fBitmap.Bounds(), "canvas", B_FOLLOW_NONE,
			B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "%s: cannot create a bitmap", sCheck);
		fBitmap.AddChild(fView);
		if (!Fill(kWhite))
			finish(sFailResult, "%s: plain drawing does not work", sCheck);
		sFailResult = kFailed;
			// From here on, any trouble is caused by the checks.
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BView* View()
	{
		return fView;
	}

	BRect Bounds() const
	{
		return fBitmap.Bounds();
	}

	bool Fill(rgb_color color)
	{
		fView->SetHighColor(color);
		fView->FillRect(Bounds());
		return Shows(color);
	}

	//! Whether the center has \a color; scaling may round it down a little.
	bool Shows(rgb_color color)
	{
		return Shows(color, (Bounds().IntegerWidth() + 1) / 2);
	}

	bool Shows(rgb_color color, int32 x)
	{
		fView->Sync();
		check_server();

		const int32 y = (Bounds().IntegerHeight() + 1) / 2;
		const uint8* pixel = (const uint8*)fBitmap.Bits()
			+ y * fBitmap.BytesPerRow() + x * 4;
		if (abs(pixel[2] - color.red) <= 4 && abs(pixel[1] - color.green) <= 4
			&& abs(pixel[0] - color.blue) <= 4) {
			return true;
		}
		printf("%s: pixel (%d, %d) is (%d, %d, %d), not (%d, %d, %d)\n",
			sCheck, (int)x, (int)y, pixel[2], pixel[1], pixel[0], color.red,
			color.green, color.blue);
		return false;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


/*!	An opaque green bitmap to draw. */
class Source : public BBitmap {
public:
	Source(int32 width, int32 height, color_space space)
		:
		BBitmap(BRect(0, 0, width - 1, height - 1), space)
	{
		if (InitCheck() != B_OK)
			finish(kCannotRun, "%s: cannot create a bitmap", sCheck);
		uint8* bits = (uint8*)Bits();
		const size_t length = BitsLength();
		for (size_t i = 0; i < length; i += 4) {
			bits[i] = kGreen.blue;
			bits[i + 1] = kGreen.green;
			bits[i + 2] = kGreen.red;
			bits[i + 3] = 255;
		}
	}
};


static BGradientLinear
red_gradient(float height)
{
	BGradientLinear gradient(0, 0, 0, height);
	gradient.AddColor(kRed, 0);
	gradient.AddColor(kRed, 255);
	return gradient;
}


/*!	The size of the color array for a rectangle that is n rows below the bitmap
	was about -n, which moved the stack pointer up by 4 * n bytes, into the
	frames of the callers. The many distances make sure to hit one that matters;
	the largest is 2 KiB, which is still within the stack.
*/
static bool
check_region()
{
	Canvas canvas(kSmallSize, kSmallSize);
	BRegion region(canvas.Bounds());
	for (int32 i = 1; i <= 256; i++) {
		const int32 y = kSmallSize + i * 2;
		region.Include(BRect(0, y, kSmallSize - 1, y));
	}
	canvas.View()->FillRegion(&region, red_gradient(kSmallSize));
	return canvas.Shows(kRed);
}


static bool
check_gradient()
{
	const int32 height = kArrayBytes / sizeof(uint32);
	Canvas canvas(2, height);
	canvas.View()->FillRect(canvas.Bounds(), red_gradient(height));
	return canvas.Shows(kRed);
}


static bool
draw_scaled(int32 height, uint32 options)
{
	Canvas canvas(2, height);
	Source source(2, 2, B_RGB32);
	canvas.View()->DrawBitmap(&source, source.Bounds(), canvas.Bounds(),
		options);
	return canvas.Shows(kGreen);
}


static bool
check_nearest()
{
	// a uint16 for each row
	return draw_scaled(kArrayBytes / 2, 0);
}


static bool
check_bilinear()
{
	// two uint16 for each row
	return draw_scaled(kArrayBytes / 4, B_FILTER_BITMAP_BILINEAR);
}


static bool
draw_wide(int32 width, drawing_mode mode, bool masked)
{
	Canvas canvas(width, 2);
	Source source(width, 2, B_RGBA32);
	BView* view = canvas.View();
	if (masked) {
		// Only the row has to be wide: AGG has 16 bit positions for the shape.
		BShape shape;
		shape.MoveTo(BPoint(0, 0));
		shape.LineTo(BPoint(kSmallSize, 0));
		shape.LineTo(BPoint(kSmallSize, 2));
		shape.LineTo(BPoint(0, 2));
		shape.Close();
		view->ClipToShape(&shape);
	}
	view->SetDrawingMode(mode);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->DrawBitmap(&source, source.Bounds(), canvas.Bounds(), 0);
	const bool passed = canvas.Shows(kGreen, kSmallSize / 2);
	if (passed && masked && !canvas.Shows(kWhite, width - 1))
		finish(kCannotRun, "%s: the mask has no effect", sCheck);
	return passed;
}


static bool
check_over()
{
	// a copy of the row
	return draw_wide(kArrayBytes / 4, B_OP_OVER, false);
}


static bool
check_composite()
{
	// a byte of the mask for each pixel
	return draw_wide(kArrayBytes, B_OP_ALPHA, true);
}


static bool
check_copy()
{
	return draw_wide(kArrayBytes, B_OP_COPY, true);
}


/*!	Fills a layer up to \a right in red. Only the part in the canvas is drawn,
	but the layer gets a bitmap for all of it.
*/
static void
draw_layer(Canvas& canvas, int32 right)
{
	BView* view = canvas.View();
	view->ClipToRect(canvas.Bounds());
	view->SetHighColor(kRed);
	view->SetDrawingMode(B_OP_OVER);
	view->BeginLayer(255);
	view->SetDrawingMode(B_OP_COPY);
		// The layer starts with another mode, this one writes directly.
	view->FillRect(BRect(0, 0, right, kSmallSize - 1));
	view->EndLayer();
}


/*!	With 4 bytes per pixel, a width of 2^29 + 129 pixels gave rows of 516
	bytes. Such a layer cannot have a bitmap, so nothing must be drawn. A bad
	app_server draws it: the 64 visible pixels of a row fit in 516 bytes, so
	this writes nothing outside of the bitmap.
	(An app_server that limits layers to the visible part may draw it, too;
	this check has to change then.)
*/
static bool
check_layer()
{
	Canvas small(kSmallSize, kSmallSize);
	draw_layer(small, kSmallSize - 1);
	if (!small.Shows(kRed))
		finish(kCannotRun, "%s: a small layer is not drawn", sCheck);

	Canvas canvas(kSmallSize, kSmallSize);
	draw_layer(canvas, (1 << 29) + 128);
	return canvas.Shows(kWhite) && canvas.Fill(kRed);
}


static const struct {
	const char*	name;
	bool		(*function)();
} kChecks[] = {
	{ "region", check_region },
	{ "gradient", check_gradient },
	{ "nearest", check_nearest },
	{ "bilinear", check_bilinear },
	{ "over", check_over },
	{ "composite", check_composite },
	{ "copy", check_copy },
	{ "layer", check_layer }
};


int
main(int argc, char** argv)
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DrawingSizeChecksTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	atomic_set64(&sDeadline, system_time() + kCheckTimeout);
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	int32 count = 0;
	int32 failed = 0;
	for (size_t i = 0; i < sizeof(kChecks) / sizeof(kChecks[0]); i++) {
		if (argc > 1 && strcmp(argv[1], kChecks[i].name) != 0)
			continue;

		sCheck = kChecks[i].name;
		atomic_set64(&sDeadline, system_time() + kCheckTimeout);
		const bool passed = kChecks[i].function();
		printf("%s: %s\n", sCheck, passed ? "ok" : "WRONG");
		fflush(stdout);
		count++;
		if (!passed)
			failed++;
	}

	if (count == 0)
		finish(kCannotRun, "there is no check named %s", argv[1]);
	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed",
		(int)failed, (int)count);
	return kCannotRun;
}
