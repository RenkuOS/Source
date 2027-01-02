/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file copy_region_test.cpp
	\brief Tests how the running app_server copies a region with many rects.

	BView::CopyBits() copies each rect of the visible region on its own, in an
	order that doesn't overwrite what has yet to be copied. The first checks
	compare every pixel after copying through complex clipping regions, in all
	directions. They pass with any correct order.

	The last check compares the time per rect for a region with that for one
	with four times as many rects. It is about the same if the time for the
	whole region is proportional to the number of its rects, and about four
	times as long if app_server compares each rect with each other one.

	Everything happens in a bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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

// A few seconds are enough even with a slow app_server; the rest is for a
// Raspberry Pi under load.
static const bigtime_t kTimeout = 50 * 1000000LL;

static const int32 kWidth = 164;
static const int32 kHeight = 104;

// With fewer rects than this, a region is not a test of their order.
static const int32 kMinRects = 200;

// The regions to measure: squares of 2 pixels, in columns 4 pixels apart. The
// larger one has four times the rows of the other.
static const int32 kColumns = 40;
static const int32 kFewRows = 13;
static const int32 kManyRows = 52;
static const int32 kSamples = 11;
static const int32 kCopiesPerSample = 8;
static const double kMaxGrowth = 2.5;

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
		if (sServer >= 0)
			check_server();
	}
	finish(sFailResult, "%s: not done within %d s", sStep,
		(int)(kTimeout / 1000000));
	return B_OK;
}


// #pragma mark - regions


static BRect
random_hole()
{
	const float left = rand() % kWidth;
	const float top = rand() % kHeight;
	return BRect(left, top, left + rand() % 4, top + rand() % 4);
}


static void
make_checkerboard(BRegion& region, int32 size, int32 columns, int32 rows)
{
	region.MakeEmpty();
	for (int32 row = 0; row < rows; row++) {
		for (int32 column = 0; column < columns; column++) {
			const float left = (column * 2 + row % 2) * size;
			const float top = row * size;
			region.Include(BRect(left, top, left + size - 1, top + size - 1));
		}
	}
}


/*!	Returns how many rects app_server has to copy: those of the part of \a clip
	that is still in \a clip, and in the bitmap, after moving it.
*/
static int32
count_copied_rects(const BRegion& clip, BRect bounds, int32 x, int32 y)
{
	BRegion source(clip);
	const BRegion inBitmap(bounds);
	source.IntersectWith(&inBitmap);
	BRegion copied(source);
	copied.OffsetBy(x, y);
	copied.IntersectWith(&source);
	return copied.CountRects();
}


// #pragma mark - pixels


static uint32*
pixel_at(const BBitmap& bitmap, int32 x, int32 y)
{
	return (uint32*)((uint8*)bitmap.Bits() + y * bitmap.BytesPerRow()) + x;
}


//!	The value before copying, which no other pixel has.
static uint32
original_pixel(int32 x, int32 y)
{
	return 0xff000000 | (y * kWidth + x);
}


/*!	Copies the whole view by (\a offsetX, \a offsetY) while it is clipped to
	\a clip, which must already be set, and checks each pixel of the bitmap.
*/
static bool
copy_is_right(const BBitmap& bitmap, BView* view, const BRegion& clip,
	int32 offsetX, int32 offsetY)
{
	view->Sync();
	for (int32 y = 0; y < kHeight; y++) {
		for (int32 x = 0; x < kWidth; x++)
			*pixel_at(bitmap, x, y) = original_pixel(x, y);
	}

	const BRect bounds = view->Bounds();
	view->CopyBits(bounds, bounds.OffsetByCopy(offsetX, offsetY));
	view->Sync();
	check_server();

	for (int32 y = 0; y < kHeight; y++) {
		for (int32 x = 0; x < kWidth; x++) {
			const int32 fromX = x - offsetX;
			const int32 fromY = y - offsetY;
			const bool copied = bounds.Contains(BPoint(fromX, fromY))
				&& clip.Contains(x, y) && clip.Contains(fromX, fromY);
			const uint32 expected = copied
				? original_pixel(fromX, fromY) : original_pixel(x, y);
			const uint32 actual = *pixel_at(bitmap, x, y);
			if (actual != expected) {
				printf("  moved by (%d, %d): pixel (%d, %d) is %#x, not %#x\n",
					(int)offsetX, (int)offsetY, (int)x, (int)y,
					(unsigned)actual, (unsigned)expected);
				return false;
			}
		}
	}
	return true;
}


static bool
check_pixels(const BBitmap& bitmap, BView* view, BRegion& clip,
	const char* name)
{
	static const BPoint kDistances[] = { BPoint(3, 2), BPoint(8, 8) };

	sStep = name;
	view->ConstrainClippingRegion(&clip);

	bool passed = true;
	int32 maxRects = 0;
	for (int32 i = 0; i < 2 && passed; i++) {
		for (int32 direction = 0; direction < 9 && passed; direction++) {
			const int32 x = (direction % 3 - 1) * (int32)kDistances[i].x;
			const int32 y = (direction / 3 - 1) * (int32)kDistances[i].y;
			if (x == 0 && y == 0)
				continue;
			const int32 rects = count_copied_rects(clip, view->Bounds(), x, y);
			if (rects < kMinRects)
				finish(kCannotRun, "%s: only %d rects", name, (int)rects);
			maxRects = max_c(maxRects, rects);
			passed = copy_is_right(bitmap, view, clip, x, y);
		}
	}

	printf("%s, up to %d rects, 8 directions: %s\n", name, (int)maxRects,
		passed ? "ok" : "WRONG");
	fflush(stdout);
	return passed;
}


// #pragma mark - time


static int
compare_times(const void* _a, const void* _b)
{
	const bigtime_t a = *(const bigtime_t*)_a;
	const bigtime_t b = *(const bigtime_t*)_b;
	return a < b ? -1 : a > b ? 1 : 0;
}


static bigtime_t
time_copies(BView* view, BRegion& clip)
{
	view->ConstrainClippingRegion(&clip);
	view->Sync();

	const BRect bounds = view->Bounds();
	const bigtime_t start = system_time();
	for (int32 i = 0; i < kCopiesPerSample; i++)
		view->CopyBits(bounds, bounds.OffsetByCopy(4, 0));
	view->Sync();
	return system_time() - start;
}


static bool
check_time(BView* view)
{
	sStep = "time per rect";

	BRegion regions[2];
	make_checkerboard(regions[0], 2, kColumns, kFewRows);
	make_checkerboard(regions[1], 2, kColumns, kManyRows);

	// Take turns, so that other load affects both.
	bigtime_t times[2][kSamples];
	for (int32 i = 0; i < kSamples; i++) {
		times[0][i] = time_copies(view, regions[0]);
		times[1][i] = time_copies(view, regions[1]);
	}
	check_server();

	double perRect[2];
	for (int32 i = 0; i < 2; i++) {
		qsort(times[i], kSamples, sizeof(bigtime_t), compare_times);
		const double median
			= (double)times[i][kSamples / 2] / kCopiesPerSample;
		const int32 rects
			= count_copied_rects(regions[i], view->Bounds(), 4, 0);
		perRect[i] = median / rects;
		printf("copying %d rects: %.1f us\n", (int)rects, median);
	}

	const double growth = perRect[1] / perRect[0];
	const bool passed = growth <= kMaxGrowth;
	printf("growth of the time per rect: %.2f times, at most %.1f: %s\n",
		growth, kMaxGrowth, passed ? "ok" : "TOO MUCH");
	return passed;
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
	BApplication app("application/x-vnd.Renku-CopyRegionTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	const BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(bounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	bitmap.AddChild(view);

	BRegion clip(bounds);
	if (!copy_is_right(bitmap, view, clip, 3, 2))
		finish(kCannotRun, "copying a single rect in a bitmap doesn't work");

	sFailResult = kFailed;
	int failed = 0;

	// the same holes each time
	srand(1);
	for (int32 i = 0; i < 500; i++)
		clip.Exclude(random_hole());
	if (!check_pixels(bitmap, view, clip, "view with holes"))
		failed++;

	make_checkerboard(clip, 4, kWidth / 8, kHeight / 4);
	if (!check_pixels(bitmap, view, clip, "checkerboard"))
		failed++;

	if (!check_time(view))
		failed++;
	bitmap.Unlock();

	finish(failed == 0 ? kPassed : kFailed, "%d of 3 checks failed", failed);
	return kCannotRun;
}
