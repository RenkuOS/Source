/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	\file
	Regression test for the cache of ClipToShape() masks in app_server.

	Usage: AlphaMaskCacheTest [cache | crash]	(default: both, crash last)

	cache: clips to one shape in a small view, then in a large view. The
	second clip renders the mask again and hands it to the cache under a key
	that is already there. An app_server that adds up its size again anyway
	runs into the 8 MiB limit of the cache with next to nothing in it, and
	from then on never caches a mask of useful size until it is restarted.
	This is visible as time: clipping to the same shape again costs as much
	as clipping to a new one. Only the ratio of the two is judged.

	crash: clips to the inverse of a shape outside of the view (such a mask
	has no bitmap), then to a visible shape. A bad app_server crashes when it
	adds up the sizes of the two masks.

	All drawing goes to an offscreen bitmap. Exit code: 0 correct, 1 bug
	present, 2 could not run. Restart app_server after a failure: a full
	cache stays full, and the next run cannot tell what filled it.
*/


#include <algorithm>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Shape.h>
#include <View.h>


enum {
	kPass = 0,
	kFail = 1,
	kCannotRun = 2
};

static const int32 kLargeSize = 1000;
	// a mask of 1 MB, rendered through a temporary bitmap of 4 MB
static const int32 kMediumSize = 300;
static const int32 kSmallSize = 16;

static const int32 kLargeMasks = 16;
	// twice what fits into 8 MiB
static const int32 kMediumMasks = 30;
	// more than two large masks, to fill the rest
static const int32 kRounds = 9;
static const double kMaxRatio = 0.5;
	// A cached mask should cost a few percent of a new one, an uncached one
	// costs the same (1.0).

static const bigtime_t kHangTimeout = 15000000;
	// A single request renders at most two large masks. That should take well
	// below a second even on a slow Raspberry Pi.

static int64 sLastReply;
static int32 sHangResult = kCannotRun;


static void
print_result(int result)
{
	static const char* const kNames[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s\n", kNames[result]);
	fflush(stdout);
}


static status_t
watchdog(void*)
{
	while (system_time() - atomic_get64(&sLastReply) < kHangTimeout)
		snooze(200000);

	// The main thread may be stuck in libbe, so do not run any destructor.
	int result = atomic_get(&sHangResult);
	printf("no answer from app_server for %d s\n",
		(int)(kHangTimeout / 1000000));
	print_result(result);
	_exit(result);
	return B_OK;
}


static void
sync_view(BView* view)
{
	view->Sync();
	atomic_set64(&sLastReply, system_time());
}


//!	Fills \a view with \a color and returns whether that reached \a bitmap.
static bool
fill_and_verify(BBitmap* bitmap, BView* view, rgb_color color)
{
	view->SetHighColor(color);
	view->FillRect(view->Bounds());
	sync_view(view);

	const uint8* pixel = (const uint8*)bitmap->Bits()
		+ kLargeSize / 2 * bitmap->BytesPerRow() + kLargeSize / 2 * 4;
	printf("pixel is %d,%d,%d, expected %d,%d,%d\n", pixel[2],
		pixel[1], pixel[0], color.red, color.green, color.blue);
	fflush(stdout);
	return pixel[2] == color.red && pixel[1] == color.green
		&& pixel[0] == color.blue;
}


//!	Reports a failure without running any destructor: they could block.
static void
fail_without_server(const char* check)
{
	printf("%s: app_server no longer draws, it probably crashed\n", check);
	print_result(kFail);
	_exit(kFail);
}


/*!	Makes \a shape a square that differs from all earlier ones by having more
	points. The cache sorts by the number of points and evicts from the low
	end, so the newest shape is also the last one of ours to be evicted.
*/
static void
make_unique_shape(BShape& shape, int32 size)
{
	static int32 sPoints = 1;
	const int32 points = sPoints++;
	const float edge = size - 1;

	shape.Clear();
	shape.MoveTo(BPoint(0, 0));
	for (int32 i = 0; i <= points; i++)
		shape.LineTo(BPoint(edge, edge * i / points));
	shape.LineTo(BPoint(0, edge));
	shape.Close();
}


//!	Returns how long app_server needs to clip \a view to \a shape.
static bigtime_t
clip(BView* view, BShape& shape)
{
	bigtime_t start = system_time();
	view->ClipToShape(&shape);
	view->ClipToPicture(NULL);
		// removes the clipping again
	sync_view(view);
	return system_time() - start;
}


/*!	Returns the time for clipping to a shape that was just used, divided by
	the time for clipping to a new shape.
*/
static double
measure_ratio(BView* view, const char* when)
{
	BShape repeatedShape;
	make_unique_shape(repeatedShape, kLargeSize);

	bigtime_t repeated[kRounds];
	bigtime_t fresh[kRounds];
	for (int32 i = 0; i < kRounds; i++) {
		clip(view, repeatedShape);
			// the previous new shape may have evicted it
		repeated[i] = clip(view, repeatedShape);

		BShape newShape;
		make_unique_shape(newShape, kLargeSize);
		fresh[i] = clip(view, newShape);
	}

	std::sort(repeated, repeated + kRounds);
	std::sort(fresh, fresh + kRounds);
	bigtime_t repeatedMedian = repeated[kRounds / 2];
	bigtime_t freshMedian = std::max(fresh[kRounds / 2], (bigtime_t)1);
	double ratio = (double)repeatedMedian / freshMedian;

	printf("cache: %s: same shape %" B_PRIdBIGTIME " us, new shape %"
		B_PRIdBIGTIME " us, ratio %.3f (limit %.1f)\n", when, repeatedMedian,
		freshMedian, ratio, kMaxRatio);
	fflush(stdout);
	return ratio;
}


static void
clip_small_then_large(BView* smallView, BView* largeView, int32 size,
	int32 count)
{
	for (int32 i = 0; i < count; i++) {
		BShape shape;
		make_unique_shape(shape, size);
		clip(smallView, shape);
		clip(largeView, shape);
	}
}


static int
check_cache(BBitmap* bitmap, BView* smallView, BView* largeView)
{
	if (measure_ratio(largeView, "before") > kMaxRatio) {
		printf("cache: masks are not cached even before the test, restart "
			"app_server and try again\n");
		return kCannotRun;
	}

	clip_small_then_large(smallView, largeView, kLargeSize, kLargeMasks);
	clip_small_then_large(smallView, largeView, kMediumSize, kMediumMasks);

	int result = measure_ratio(largeView, "after") > kMaxRatio
		? kFail : kPass;
	// Without app_server, the times mean nothing.
	if (!fill_and_verify(bitmap, largeView, make_color(0, 255, 0)))
		fail_without_server("cache");

	printf("cache: masks are %s cached\n",
		result == kPass ? "still" : "no longer");
	return result;
}


static int
check_crash(BBitmap* bitmap, BView* view)
{
	BShape visible;
	make_unique_shape(visible, kLargeSize);
	view->ClipToShape(&visible);
	bool drawn = fill_and_verify(bitmap, view, make_color(0, 0, 255));
	view->ClipToPicture(NULL);
	if (!drawn) {
		printf("crash: drawing with a single clip does not work\n");
		return kCannotRun;
	}

	// The mask is only cut down to the view, and thus empty, if the shape is
	// larger than the view.
	BShape outside;
	outside.MoveTo(BPoint(2 * kLargeSize, 0));
	outside.LineTo(BPoint(4 * kLargeSize, 0));
	outside.LineTo(BPoint(4 * kLargeSize, kLargeSize));
	outside.Close();

	view->ClipToInverseShape(&outside);
	view->ClipToShape(&visible);
	if (!fill_and_verify(bitmap, view, make_color(255, 0, 0)))
		fail_without_server("crash");

	view->ClipToPicture(NULL);
	sync_view(view);
	printf("crash: app_server survived\n");
	return kPass;
}


static int
run_checks(bool cache, bool crash)
{
	BRect bounds(0, 0, kLargeSize - 1, kLargeSize - 1);
	BBitmap bitmap(bounds, B_BITMAP_ACCEPTS_VIEWS, B_RGB32);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock()) {
		printf("could not create the offscreen bitmap\n");
		return kCannotRun;
	}

	BView* largeView = new BView(bounds, "large", B_FOLLOW_NONE, B_WILL_DRAW);
	BView* smallView = new BView(BRect(0, 0, kSmallSize - 1, kSmallSize - 1),
		"small", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(largeView);
	bitmap.AddChild(smallView);
	if (!fill_and_verify(&bitmap, largeView, make_color(255, 255, 0))) {
		printf("drawing to the offscreen bitmap does not work\n");
		bitmap.Unlock();
		return kCannotRun;
	}
	atomic_set(&sHangResult, kFail);

	int cacheResult = cache
		? check_cache(&bitmap, smallView, largeView) : kPass;
	int crashResult = crash ? check_crash(&bitmap, largeView) : kPass;
	bitmap.Unlock();

	if (cacheResult == kFail || crashResult == kFail)
		return kFail;
	return std::max(cacheResult, crashResult);
}


int
main(int argc, char** argv)
{
	bool cache = argc == 1 || strcmp(argv[1], "cache") == 0;
	bool crash = argc == 1 || strcmp(argv[1], "crash") == 0;
	if (argc > 2 || (!cache && !crash)) {
		fprintf(stderr, "usage: %s [cache | crash]\n", argv[0]);
		return kCannotRun;
	}

	atomic_set64(&sLastReply, system_time());
	thread_id thread = spawn_thread(watchdog, "watchdog",
		B_NORMAL_PRIORITY, NULL);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		printf("could not start the watchdog\n");
		print_result(kCannotRun);
		return kCannotRun;
	}

	status_t status = B_OK;
	BApplication app("application/x-vnd.Renku-AlphaMaskCacheTest", &status);
	if (status != B_OK) {
		printf("no connection to app_server: %s\n", strerror(status));
		print_result(kCannotRun);
		return kCannotRun;
	}

	int result = run_checks(cache, crash);
	print_result(result);
	return result;
}
