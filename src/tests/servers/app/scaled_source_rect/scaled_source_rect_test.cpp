/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file scaled_source_rect_test.cpp
	\brief Tests that scaling up a part of a bitmap uses only that part.

	Red cells of an otherwise blue bitmap are scaled up with
	B_FILTER_BITMAP_BILINEAR. No blue may get into the result, and all of the
	destination must be drawn. As a control, the whole bitmap is scaled up as
	well, and compared with values calculated here.

	For a cell at the end of the bitmap, a bad app_server reads up to one row
	and one pixel behind the bitmap. The test checks that this memory exists, so
	that this is harmless. Nothing is ever written there.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Region.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum mode {
	kCopy,
	kOverlay,
	kOver
		// not optimized, drawn by AGG
};

struct check {
	const char*	name;
	mode		drawingMode;
	int32		height;
		// of the source bitmap, which is kSourceSize wide
	BRect		cell;
	float		scaleX;
	float		scaleY;
	bool		clipped;
};

static const int32 kSourceSize = 16;

static const BRect kInner(5, 5, 10, 10);
static const BRect kCorner(10, 10, 15, 15);
static const BRect kFirstPixel(0, 0, 0, 0);

// With a scale of 4, the last column and row of kCorner are hit exactly, before
// the end of the destination.
static const check kChecks[] = {
	{ "copy, inner", kCopy, 16, kInner, 3, 5, false },
	{ "copy, inner, scale 2.5", kCopy, 16, kInner, 2.5, 2.5, false },
	{ "copy, inner, clipped", kCopy, 16, kInner, 3, 5, true },
	{ "copy, corner", kCopy, 16, kCorner, 3, 5, false },
	{ "copy, corner, scale 4", kCopy, 16, kCorner, 4, 4, false },
	{ "copy, first pixel", kCopy, 16, kFirstPixel, 8, 6, false },
	{ "copy, first pixel of a single row", kCopy, 1, kFirstPixel, 8, 6, false },
	{ "overlay, inner", kOverlay, 16, kInner, 3, 5, false },
	{ "overlay, corner", kOverlay, 16, kCorner, 3, 5, false },
	{ "over, inner", kOver, 16, kInner, 3, 5, false },
	{ "over, corner", kOver, 16, kCorner, 3, 5, false }
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBounds(0, 0, 127, 127);
static const BPoint kDestination(20, 10);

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


/*!	A bitmap that is red in \a cell, and blue elsewhere. */
class Source {
public:
	Source(int32 height, BRect cell)
		:
		fBitmap(BRect(0, 0, kSourceSize - 1, height - 1), B_RGBA32)
	{
		if (fBitmap.InitCheck() != B_OK)
			finish(kCannotRun, "cannot create a bitmap");

		for (int32 y = 0; y < height; y++) {
			for (int32 x = 0; x < kSourceSize; x++) {
				uint8* pixel = Pixel(x, y);
				const bool red = cell.Contains(BPoint(x, y));
				pixel[0] = red ? 0 : 255;
				pixel[1] = 0;
				pixel[2] = red ? 255 : 0;
				pixel[3] = 255;
			}
		}

		// See above. The area is shared with app_server.
		const uint8* end = (const uint8*)fBitmap.Bits() + fBitmap.BitsLength();
		area_info info;
		if (get_area_info(area_for(fBitmap.Bits()), &info) != B_OK
			|| end + fBitmap.BytesPerRow() + 4
				> (const uint8*)info.address + info.size) {
			finish(kCannotRun, "%s: the bitmap is at the end of its area",
				sStep);
		}
	}

	uint8* Pixel(int32 x, int32 y) const
	{
		return (uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

	const BBitmap* Bitmap() const
	{
		return &fBitmap;
	}

private:
	BBitmap	fBitmap;
};


/*!	A black bitmap to draw into. */
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 0, fBitmap.BitsLength());
		fView->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(fView);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void Draw(const Source& source, BRect from, BRect to, mode drawingMode,
		BRegion* clipping)
	{
		if (clipping != NULL)
			fView->ConstrainClippingRegion(clipping);
		if (drawingMode == kOverlay) {
			fView->SetDrawingMode(B_OP_ALPHA);
			fView->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		} else
			fView->SetDrawingMode(drawingMode == kCopy ? B_OP_COPY : B_OP_OVER);

		fView->DrawBitmapAsync(source.Bitmap(), from, to,
			B_FILTER_BITMAP_BILINEAR);
		fView->Sync();
		check_server();
	}

	const uint8* Pixel(int32 x, int32 y) const
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


static BRect
destination_rect(BRect from, float scaleX, float scaleY)
{
	return BRect(kDestination.x, kDestination.y,
		kDestination.x + (from.Width() + 1) * scaleX - 1,
		kDestination.y + (from.Height() + 1) * scaleY - 1);
}


static bool
run_check(const check& which)
{
	sStep = which.name;
	const BRect to = destination_rect(which.cell, which.scaleX, which.scaleY);

	// Two rects, which begin and end within the destination, or at its end.
	BRegion clipping(to);
	if (which.clipped) {
		clipping.Set(BRect(to.left + 2, to.top + 3, to.right - 5, to.top + 9));
		clipping.Include(BRect(to.left + 4, to.top + 10, to.right, to.bottom));
	}

	Source source(which.height, which.cell);
	Canvas canvas;
	canvas.Draw(source, which.cell, to, which.drawingMode,
		which.clipped ? &clipping : NULL);

	int32 maxBlue = 0;
	int32 minRed = 255;
	int32 outside = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const uint8* pixel = canvas.Pixel(x, y);
			if (clipping.Contains(BPoint(x, y))) {
				maxBlue = max_c(maxBlue, (int32)pixel[0]);
				minRed = min_c(minRed, (int32)pixel[2]);
			} else if (pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 0)
				outside++;
		}
	}

	// The weights are rounded down, up to three times: 255 becomes 250.
	const bool ok = maxBlue == 0 && minRed >= 245 && outside == 0;
	printf("%s: blue up to %d (expected 0), red down to %d (expected 245 or "
		"more), %d pixels outside: %s\n", sStep, (int)maxBlue, (int)minRed,
		(int)outside, ok ? "ok" : "WRONG");
	fflush(stdout);
	return ok;
}


/*!	The pixel index and its weight for a destination pixel, when the whole of
	\a size pixels is scaled. The next pixel has the rest of the weight.
*/
static void
get_weight(int32 i, int32 size, double scale, int32& index, int32& weight)
{
	const float position = i * (size - 1) / (size * scale - 1);
	index = (int32)position;
	weight = 255 - (int32)((position - index) * 255);
}


/*!	Scaling a whole bitmap must not change. Also shows that the bitmap is
	filtered at all.
*/
static bool
run_whole_bitmap_check()
{
	sStep = "copy, whole bitmap";
	const float scaleX = 3;
	const float scaleY = 5;
	Source source(kSourceSize, kInner);
	const BRect from = source.Bitmap()->Bounds();
	const BRect to = destination_rect(from, scaleX, scaleY);
	Canvas canvas;
	canvas.Draw(source, from, to, kCopy, NULL);

#ifdef __i386__
	// The SIMD version rounds differently.
	const int32 tolerance = 3;
#else
	const int32 tolerance = 0;
#endif

	int32 blended = 0;
	int32 wrong = 0;
	int32 maxDifference = 0;
	const int32 width = to.IntegerWidth() + 1;
	const int32 height = to.IntegerHeight() + 1;
	for (int32 y = 0; y < height; y++) {
		int32 row, top;
		get_weight(y, kSourceSize, scaleY, row, top);
		for (int32 x = 0; x < width; x++) {
			int32 column, left;
			get_weight(x, kSourceSize, scaleX, column, left);
			const uint8* pixel = canvas.Pixel((int32)to.left + x,
				(int32)to.top + y);
			if (pixel[0] > 20 && pixel[2] > 20)
				blended++;

			// There is no next pixel for the last one.
			const bool lastX = x == width - 1;
			const bool lastY = y == height - 1;
			const uint8* s = source.Pixel(column, row);
			const uint8* right = lastX ? s : source.Pixel(column + 1, row);
			const uint8* below = lastY ? s : source.Pixel(column, row + 1);
			const uint8* belowRight = lastX ? below
				: lastY ? right : source.Pixel(column + 1, row + 1);
			int32 difference = 0;
			for (int32 i = 0; i < 3; i++) {
				int32 expected;
				if (lastX && lastY)
					expected = s[i];
				else if (lastX)
					expected = (s[i] * top + below[i] * (255 - top)) >> 8;
				else if (lastY)
					expected = (s[i] * left + right[i] * (255 - left)) >> 8;
				else {
					expected = ((s[i] * left + right[i] * (255 - left)) * top
						+ (below[i] * left + belowRight[i] * (255 - left))
							* (255 - top)) >> 16;
				}
				const int32 d = expected - pixel[i];
				difference = max_c(difference, d < 0 ? -d : d);
			}
			if (difference > tolerance)
				wrong++;
			maxDifference = max_c(maxDifference, difference);
		}
	}
	if (blended == 0)
		finish(kCannotRun, "%s: not filtered", sStep);

	printf("%s: %d of %d pixels wrong, by up to %d (allowed: %d), %d blended: "
		"%s\n", sStep, (int)wrong, (int)(width * height), (int)maxDifference,
		(int)tolerance, (int)blended, wrong == 0 ? "ok" : "WRONG");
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
	BApplication app("application/x-vnd.Renku-ScaledSourceRectTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	sFailResult = kFailed;
	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int failed = run_whole_bitmap_check() ? 0 : 1;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count + 1);
	return kCannotRun;
}
