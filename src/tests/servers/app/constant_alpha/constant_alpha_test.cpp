/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file constant_alpha_test.cpp
	\brief Tests that B_OP_ALPHA doesn't depend on the previous drawing mode.

	For every alpha function with B_CONSTANT_ALPHA, and for some values that
	don't exist, the same rect, ellipse, text and bitmap are drawn after
	different previous drawing modes. The pixels must be identical.

	The results of B_ALPHA_OVERLAY and B_ALPHA_COMPOSITE are compared with
	values calculated here. The other functions are only documented to work with
	B_PIXEL_ALPHA; for shapes and text in the high color, where both mean the
	same alpha, they must draw what they draw with B_PIXEL_ALPHA.

	With subpixel anti-aliasing, app_server doesn't draw text and ellipses with
	those other functions. The checks are valid there, too, but then only the
	rect and the bitmap show anything for them.

	Everything is drawn into a bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

struct blending {
	const char*	name;
	int32		mode;
	int32		source;
	int32		function;
		// not the enums, as some values don't exist
};

#define CONSTANT(function) \
	{ #function, B_OP_ALPHA, B_CONSTANT_ALPHA, B_ALPHA_##function }

static const blending kChecks[] = {
	CONSTANT(OVERLAY), CONSTANT(COMPOSITE),
	CONSTANT(COMPOSITE_SOURCE_IN), CONSTANT(COMPOSITE_SOURCE_OUT),
	CONSTANT(COMPOSITE_SOURCE_ATOP), CONSTANT(COMPOSITE_DESTINATION_OVER),
	CONSTANT(COMPOSITE_DESTINATION_IN), CONSTANT(COMPOSITE_DESTINATION_OUT),
	CONSTANT(COMPOSITE_DESTINATION_ATOP), CONSTANT(COMPOSITE_XOR),
	CONSTANT(COMPOSITE_CLEAR), CONSTANT(COMPOSITE_DIFFERENCE),
	CONSTANT(COMPOSITE_LIGHTEN), CONSTANT(COMPOSITE_DARKEN),
	{ "constant alpha, unknown function", B_OP_ALPHA, B_CONSTANT_ALPHA, 99 },
	{ "pixel alpha, unknown function", B_OP_ALPHA, B_PIXEL_ALPHA, 99 },
	{ "unknown source alpha", B_OP_ALPHA, 7, B_ALPHA_OVERLAY },
	{ "unknown drawing mode", 42, B_PIXEL_ALPHA, B_ALPHA_OVERLAY }
};

// B_OP_ALPHA is with B_PIXEL_ALPHA and B_ALPHA_OVERLAY.
static const drawing_mode kPrevious[] = {
	B_OP_COPY, B_OP_INVERT, B_OP_ERASE, B_OP_ADD, B_OP_ALPHA
};
static const char* kPreviousNames[] = {
	"B_OP_COPY", "B_OP_INVERT", "B_OP_ERASE", "B_OP_ADD", "pixel alpha"
};
static const int32 kPreviousCount = sizeof(kPrevious) / sizeof(kPrevious[0]);

static const int32 kSize = 64;

// All of them cover both halves of the background.
static const BRect kRect(4, 4, 59, 13);
static const BRect kEllipse(4, 18, 59, 29);
static const BRect kBitmap(4, 50, 59, 59);
	// the only one that isn't drawn in the high color, below all others

static const rgb_color kHigh = { 240, 20, 130, 128 };
static const rgb_color kLeft = { 200, 100, 50, 255 };
static const rgb_color kRight = { 60, 120, 180, 128 };
static const rgb_color kSource = { 10, 200, 30, 255 };
	// every other row of the bitmap has an alpha of kSourceAlpha instead
static const uint8 kSourceAlpha = 100;

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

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


static rgb_color
background(int32 x)
{
	return x < kSize / 2 ? kLeft : kRight;
}


struct Image {
	uint8	pixels[kSize][kSize][4];
};


static int32
count_different(const Image& a, const Image& b, int32 rows)
{
	int32 count = 0;
	for (int32 i = 0; i < rows * kSize; i++) {
		if (memcmp(a.pixels[0][i], b.pixels[0][i], 4) != 0)
			count++;
	}
	return count;
}


class Canvas {
public:
	Canvas()
		:
		fBitmap(BRect(0, 0, kSize - 1, kSize - 1), B_RGBA32, true),
		fSource(kBitmap.OffsetToCopy(B_ORIGIN), B_RGBA32),
		fView(new BView(fBitmap.Bounds(), "canvas", B_FOLLOW_NONE,
			B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || fSource.InitCheck() != B_OK
			|| fBitmap.BitsLength() != (int32)sizeof(Image)
			|| !fBitmap.Lock()) {
			finish(kCannotRun, "cannot create a bitmap");
		}

		for (int32 y = 0; y <= kBitmap.IntegerHeight(); y++) {
			rgb_color color = kSource;
			if (y % 2 != 0)
				color.alpha = kSourceAlpha;
			for (int32 x = 0; x <= kBitmap.IntegerWidth(); x++)
				_SetPixel(fSource, x, y, color);
		}

		fView->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(fView);
		fView->SetHighColor(kHigh);
		fView->SetFontSize(12);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	/*!	Draws the same things with \a how, after setting \a previous. */
	void Draw(drawing_mode previous, const blending& how, Image& image)
	{
		fView->Sync();
		for (int32 y = 0; y < kSize; y++) {
			for (int32 x = 0; x < kSize; x++)
				_SetPixel(fBitmap, x, y, background(x));
		}

		fView->SetDrawingMode(B_OP_COPY);
		fView->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		fView->SetDrawingMode(previous);

		fView->SetBlendingMode((source_alpha)how.source,
			(alpha_function)how.function);
		fView->SetDrawingMode((drawing_mode)how.mode);

		fView->FillRect(kRect);
		fView->FillEllipse(kEllipse);
		fView->DrawString("HHHHHH", BPoint(4, 44));
		fView->DrawBitmapAsync(&fSource, kBitmap.LeftTop());
		fView->Sync();
		check_server();

		// The bitmap has no padding, as a row has a multiple of 4 bytes.
		memcpy(&image, fBitmap.Bits(), sizeof(image));
	}

private:
	static void _SetPixel(const BBitmap& bitmap, int32 x, int32 y,
		rgb_color color)
	{
		uint8* pixel = (uint8*)bitmap.Bits() + y * bitmap.BytesPerRow() + x * 4;
		pixel[0] = color.blue;
		pixel[1] = color.green;
		pixel[2] = color.red;
		pixel[3] = color.alpha;
	}

	BBitmap	fBitmap;
	BBitmap	fSource;
	BView*	fView;
};


/*!	The largest difference between the pixels in \a rect, and \a source drawn
	with constant alpha. B_ALPHA_OVERLAY takes the background as opaque.
*/
static int32
max_error(const Image& image, BRect rect, bool bitmap, bool overlay)
{
	double maxError = 0;
	for (int32 y = (int32)rect.top; y <= (int32)rect.bottom; y++) {
		const rgb_color source = bitmap ? kSource : kHigh;
		double alpha = kHigh.alpha / 255.0;
		if (bitmap && (y - (int32)kBitmap.top) % 2 != 0)
			alpha *= kSourceAlpha / 255.0;

		for (int32 x = (int32)rect.left; x <= (int32)rect.right; x++) {
			const rgb_color back = background(x);
			const double rest
				= (overlay ? 1 : back.alpha / 255.0) * (1 - alpha);
			const double sum = alpha + rest;
			const double expected[4] = {
				(source.blue * alpha + back.blue * rest) / sum,
				(source.green * alpha + back.green * rest) / sum,
				(source.red * alpha + back.red * rest) / sum,
				sum * 255
			};
			for (int32 i = 0; i < 4; i++) {
				const double error = fabs(expected[i] - image.pixels[y][x][i]);
				maxError = max_c(maxError, error);
			}
		}
	}
	return (int32)ceil(maxError);
}


static bool
run_check(Canvas& canvas, const blending& how)
{
	sStep = how.name;
	Image first;
	canvas.Draw(kPrevious[0], how, first);

	bool ok = true;
	for (int32 i = 1; i < kPreviousCount; i++) {
		Image image;
		canvas.Draw(kPrevious[i], how, image);
		const int32 different = count_different(image, first, kSize);
		if (different != 0) {
			printf("  %d pixels differ after %s and after %s\n",
				(int)different, kPreviousNames[0], kPreviousNames[i]);
			ok = false;
		}
	}

	if (how.source == B_CONSTANT_ALPHA && how.function <= B_ALPHA_COMPOSITE) {
		// Every step of the calculation in app_server rounds down.
		const int32 kTolerance = 3;
		const bool overlay = how.function == B_ALPHA_OVERLAY;
		// Without the borders, which may be anti-aliased.
		const BRect rect(6, 4, 57, 13);
		const BRect ellipse(20, 21, 43, 26);
		const int32 error = max_c(max_error(first, rect, false, overlay),
			max_c(max_error(first, ellipse, false, overlay),
				max_error(first, kBitmap, true, overlay)));
		if (error > kTolerance) {
			printf("  wrong by up to %d, allowed: %d\n", (int)error,
				(int)kTolerance);
			ok = false;
		}
	} else if (how.source == B_CONSTANT_ALPHA
		&& how.function <= B_ALPHA_COMPOSITE_DARKEN) {
		blending pixelAlpha = how;
		pixelAlpha.source = B_PIXEL_ALPHA;
		Image reference;
		canvas.Draw(B_OP_COPY, pixelAlpha, reference);
		const int32 different = count_different(first, reference,
			(int32)kBitmap.top);
		if (different != 0) {
			printf("  %d pixels of the shapes and text differ from "
				"B_PIXEL_ALPHA\n", (int)different);
			ok = false;
		}
	}

	printf("%s: %s\n", sStep, ok ? "ok" : "WRONG");
	fflush(stdout);
	return ok;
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
	BApplication app("application/x-vnd.Renku-ConstantAlphaTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	Canvas canvas;
	sFailResult = kFailed;
	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int failed = 0;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(canvas, kChecks[i]))
			failed++;
	}

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count);
	return kCannotRun;
}
