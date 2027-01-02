/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	\file
	Regression test for the cache of ClipToShape() masks in app_server.

	Usage: AlphaMaskCacheTest [cache | keep | nested | crash]	(default: all)

	cache: clips to one shape in a small view, then in a large view. The
	second clip renders the mask again and hands it to the cache under a key
	that is already there. An app_server that adds up its size again anyway
	runs into the 8 MiB limit of the cache with next to nothing in it, and
	from then on never caches a mask of useful size until it is restarted.
	This is visible as time: clipping to the same shape again costs as much
	as clipping to a new one. Only the ratio of the two is judged.

	keep: fills the cache with masks that are not used again. Then clips to the
	same few shapes in every round, as a page that is painted again and again,
	and to one new shape per round. The few fit into the cache easily, so none
	of them should be rendered again after the first round. A bad app_server
	keeps the old masks and evicts those in use. Then the same for shapes whose
	first mask was rendered for a small view, which is no use in a large one.
	Counts the clips that took longer than halfway from a repeated clip to one
	to a new shape, both measured in the same rounds.

	nested: the same measurements for a shape inside of another one. Both are
	set again for every clip, as when a page is painted again. A bad app_server
	recognizes the outer mask, but not the inner one, and always renders that
	again. One that counts the bitmap of the outer mask for each inner one
	keeps too few of them. Then compares the pixels with those of new masks,
	after a change of the outer shape, after scrolling and in a larger view.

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

#include <vector>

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
static const int32 kPageMasks = 5;
	// 5 MB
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
	points. A cache that evicts in sort order starts at the low end, one that
	evicts by age at the oldest: both evict the newest shape of ours last.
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


/*!	Returns how long app_server needs to clip \a view to \a shape, inside of
	\a outer if there is one.
*/
static bigtime_t
clip(BView* view, BShape& shape, BShape* outer = NULL)
{
	bigtime_t start = system_time();
	if (outer != NULL)
		view->ClipToShape(outer);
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
measure_ratio(BView* view, const char* when, BShape* outer = NULL)
{
	BShape repeatedShape;
	make_unique_shape(repeatedShape, kLargeSize);

	bigtime_t repeated[kRounds];
	bigtime_t fresh[kRounds];
	for (int32 i = 0; i < kRounds; i++) {
		clip(view, repeatedShape, outer);
			// the previous new shape may have evicted it
		repeated[i] = clip(view, repeatedShape, outer);

		BShape newShape;
		make_unique_shape(newShape, kLargeSize);
		fresh[i] = clip(view, newShape, outer);
	}

	std::sort(repeated, repeated + kRounds);
	std::sort(fresh, fresh + kRounds);
	bigtime_t repeatedMedian = repeated[kRounds / 2];
	bigtime_t freshMedian = std::max(fresh[kRounds / 2], (bigtime_t)1);
	double ratio = (double)repeatedMedian / freshMedian;

	printf("%s: same shape %" B_PRIdBIGTIME " us, new shape %"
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
	if (measure_ratio(largeView, "cache: before") > kMaxRatio) {
		printf("cache: masks are not cached even before the test, restart "
			"app_server and try again\n");
		return kCannotRun;
	}

	clip_small_then_large(smallView, largeView, kLargeSize, kLargeMasks);
	clip_small_then_large(smallView, largeView, kMediumSize, kMediumMasks);

	int result = measure_ratio(largeView, "cache: after") > kMaxRatio
		? kFail : kPass;
	// Without app_server, the times mean nothing.
	if (!fill_and_verify(bitmap, largeView, make_color(0, 255, 0)))
		fail_without_server("cache");

	printf("cache: masks are %s cached\n",
		result == kPass ? "still" : "no longer");
	return result;
}


static bigtime_t
median(bigtime_t* times, int32 count)
{
	std::sort(times, times + count);
	return times[count / 2];
}


/*!	Prints how many of the \a times are above \a limit. A quarter of them may
	be, as other threads can delay any of them.
*/
static int
judge_new_masks(const char* what, const bigtime_t* times, int32 count,
	bigtime_t limit)
{
	int32 made = 0;
	for (int32 i = 0; i < count; i++) {
		if (times[i] > limit)
			made++;
	}
	printf("%s: %d of %d rendered again (limit %d)\n", what, (int)made,
		(int)count, (int)(count / 4));
	fflush(stdout);
	return made > count / 4 ? kFail : kPass;
}


static int
check_keep(BBitmap* bitmap, BView* smallView, BView* largeView)
{
	// The shapes of the page come first in the sort order.
	BShape page[kPageMasks];
	for (int32 i = 0; i < kPageMasks; i++)
		make_unique_shape(page[i], kLargeSize);

	for (int32 i = 0; i < kLargeMasks; i++) {
		BShape unused;
		make_unique_shape(unused, kLargeSize);
		clip(largeView, unused);
	}

	bigtime_t first[kRounds * kPageMasks];
	bigtime_t repeated[kRounds * kPageMasks];
	bigtime_t fresh[kRounds];
	for (int32 i = 0; i < kPageMasks; i++)
		clip(largeView, page[i]);
	for (int32 round = 0; round < kRounds; round++) {
		for (int32 i = 0; i < kPageMasks; i++) {
			const int32 index = round * kPageMasks + i;
			first[index] = clip(largeView, page[i]);
			repeated[index] = clip(largeView, page[i]);
		}

		BShape newShape;
		make_unique_shape(newShape, kLargeSize);
		fresh[round] = clip(largeView, newShape);
	}

	bigtime_t otherView[kRounds];
	for (int32 i = 0; i < kRounds; i++) {
		BShape shape;
		make_unique_shape(shape, kLargeSize);
		clip(smallView, shape);
		clip(largeView, shape);
		otherView[i] = clip(largeView, shape);
	}

	// Without app_server, the times mean nothing.
	if (!fill_and_verify(bitmap, largeView, make_color(0, 255, 255)))
		fail_without_server("keep");

	const bigtime_t repeatedMedian = median(repeated, kRounds * kPageMasks);
	const bigtime_t freshMedian = median(fresh, kRounds);
	printf("keep: repeated clip %" B_PRIdBIGTIME " us, new shape %"
		B_PRIdBIGTIME " us\n", repeatedMedian, freshMedian);
	if (repeatedMedian > freshMedian * kMaxRatio) {
		printf("keep: cannot tell cached masks from new ones\n");
		return kCannotRun;
	}

	const bigtime_t limit = (repeatedMedian + freshMedian) / 2;
	const int pageResult = judge_new_masks("keep: masks in use", first,
		kRounds * kPageMasks, limit);
	const int viewResult = judge_new_masks(
		"keep: masks first used in a small view", otherView, kRounds, limit);
	return std::max(pageResult, viewResult);
}


/*!	Makes \a shape a diamond in \a frame. Repeating its first point
	\a repeats times makes it another shape for the cache, but does not change
	any pixel.
*/
static void
make_diamond(BShape& shape, BRect frame, int32 repeats)
{
	const BPoint center((frame.left + frame.right) / 2,
		(frame.top + frame.bottom) / 2);

	shape.Clear();
	shape.MoveTo(BPoint(center.x, frame.top));
	for (int32 i = 0; i < repeats; i++)
		shape.LineTo(BPoint(center.x, frame.top));
	shape.LineTo(BPoint(frame.right, center.y));
	shape.LineTo(BPoint(center.x, frame.bottom));
	shape.LineTo(BPoint(frame.left, center.y));
	shape.Close();
}


typedef std::vector<uint8> Pixels;


//!	Fills \a view through both clips and returns all pixels of \a bitmap.
static Pixels
draw_nested(BBitmap* bitmap, BView* view, BRect outerFrame, BRect innerFrame,
	bool inverse, int32 repeats)
{
	BShape outer;
	BShape inner;
	make_diamond(outer, outerFrame, repeats);
	make_diamond(inner, innerFrame, repeats);

	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());
	view->ClipToShape(&outer);
	if (inverse)
		view->ClipToInverseShape(&inner);
	else
		view->ClipToShape(&inner);
	view->SetHighColor(0, 0, 0);
	view->FillRect(view->Bounds());
	view->ClipToPicture(NULL);
	sync_view(view);

	const uint8* bits = (const uint8*)bitmap->Bits();
	return Pixels(bits, bits + bitmap->BitsLength());
}


/*!	Draws with masks that the cache may know, twice, and compares the pixels
	with those of masks it cannot know.
*/
static bool
compare_nested(const char* what, BBitmap* bitmap, BView* view,
	BRect outerFrame, BRect innerFrame, bool inverse, Pixels* _pixels = NULL)
{
	static int32 sRepeats = 0;

	const Pixels first = draw_nested(bitmap, view, outerFrame, innerFrame,
		inverse, 0);
	const Pixels second = draw_nested(bitmap, view, outerFrame, innerFrame,
		inverse, 0);
	const Pixels expected = draw_nested(bitmap, view, outerFrame, innerFrame,
		inverse, ++sRepeats);
	if (_pixels != NULL)
		*_pixels = expected;

	const bool equal = first == expected && second == expected;
	printf("nested: %s%s: pixels are %s\n", what, inverse ? ", inverse" : "",
		equal ? "right" : "WRONG");
	fflush(stdout);
	return equal;
}


/*!	Enlarges \a view while both clips are set. The outer mask was cut to the
	view and is made again, so the inner one has to follow.
*/
static bool
compare_resized(BBitmap* bitmap, BView* view, BRect outerFrame,
	BRect innerFrame)
{
	const float smallEdge = kSmallSize - 1;
	const float largeEdge = kLargeSize - 1;
	BShape outer;
	BShape inner;
	make_diamond(outer, outerFrame, 0);
	make_diamond(inner, innerFrame, 0);

	view->ResizeTo(largeEdge, largeEdge);
	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());
	view->ResizeTo(smallEdge, smallEdge);
	view->ClipToShape(&outer);
	view->ClipToShape(&inner);
	view->ResizeTo(largeEdge, largeEdge);
	view->PushState();
	view->PopState();
		// makes app_server look at the size of the view
	view->SetHighColor(0, 0, 0);
	view->FillRect(view->Bounds());
	view->ClipToPicture(NULL);
	sync_view(view);

	const uint8* bits = (const uint8*)bitmap->Bits();
	const Pixels pixels(bits, bits + bitmap->BitsLength());
	const Pixels expected = draw_nested(bitmap, view, outerFrame, innerFrame,
		false, 1);
	view->ResizeTo(smallEdge, smallEdge);

	const bool equal = pixels == expected;
	printf("nested: view enlarged while clipped: pixels are %s\n",
		equal ? "right" : "WRONG");
	fflush(stdout);
	return equal;
}


static int
check_nested_pixels(BBitmap* bitmap, BView* smallView, BView* largeView)
{
	const BRect outer(100, 100, 700, 700);
	const BRect otherOuter(300, 200, 900, 800);
	const BRect inner(200, 150, 800, 750);
	// These are cut to the view.
	const BRect largeOuter(-300, -300, 1500, 1500);
	const BRect largeInner(-100, -200, 1400, 1300);
	// This one is not cut to the small view, but reaches out of it.
	const BRect smallInner(8, 8, 20, 20);

	bool right = true;
	for (int32 i = 0; i < 2; i++) {
		const bool inverse = i == 1;
		Pixels before;
		Pixels after;
		right &= compare_nested("first outer shape", bitmap, largeView, outer,
			inner, inverse, &before);
		right &= compare_nested("other outer shape", bitmap, largeView,
			otherOuter, inner, inverse, &after);
		if (before == after) {
			printf("nested: the outer shape makes no difference\n");
			return kCannotRun;
		}
		right &= compare_nested("first outer shape again", bitmap, largeView,
			outer, inner, inverse);

		right &= compare_nested("larger than the view", bitmap, largeView,
			largeOuter, largeInner, inverse);
		largeView->ScrollTo(BPoint(200, 150));
		right &= compare_nested("scrolled", bitmap, largeView, largeOuter,
			largeInner, inverse);
		largeView->ScrollTo(B_ORIGIN);
		right &= compare_nested("scrolled back", bitmap, largeView, largeOuter,
			largeInner, inverse);

		// The small view has to be the first one to use this outer shape.
		const BRect newOuter = largeOuter.OffsetByCopy(i + 1, 0);
		draw_nested(bitmap, smallView, newOuter, smallInner, inverse, 0);
		right &= compare_nested("after a small view", bitmap, largeView,
			newOuter, smallInner, inverse);
	}
	right &= compare_resized(bitmap, smallView, largeOuter.OffsetByCopy(3, 0),
		smallInner);
	return right ? kPass : kFail;
}


static int
check_nested(BBitmap* bitmap, BView* smallView, BView* largeView)
{
	if (measure_ratio(largeView, "nested: single shape") > kMaxRatio) {
		printf("nested: not even single masks are cached\n");
		return kCannotRun;
	}

	BShape outer;
	make_unique_shape(outer, kLargeSize);
	int result = measure_ratio(largeView, "nested: inside of another shape",
		&outer) > kMaxRatio ? kFail : kPass;

	BShape page[kPageMasks];
	for (int32 i = 0; i < kPageMasks; i++) {
		make_unique_shape(page[i], kLargeSize);
		clip(largeView, page[i], &outer);
	}

	bigtime_t times[kRounds * kPageMasks];
	bigtime_t fresh[kRounds];
	for (int32 round = 0; round < kRounds; round++) {
		for (int32 i = 0; i < kPageMasks; i++) {
			times[round * kPageMasks + i]
				= clip(largeView, page[i], &outer);
		}

		BShape newShape;
		make_unique_shape(newShape, kLargeSize);
		fresh[round] = clip(largeView, newShape, &outer);
	}
	result = std::max(result, judge_new_masks("nested: masks in use", times,
		kRounds * kPageMasks, (bigtime_t)(median(fresh, kRounds) * kMaxRatio)));

	const int pixelResult = check_nested_pixels(bitmap, smallView, largeView);

	// Without app_server, neither times nor pixels mean anything.
	if (!fill_and_verify(bitmap, largeView, make_color(255, 0, 255)))
		fail_without_server("nested");
	return result == kFail ? kFail : std::max(result, pixelResult);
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
run_checks(bool cache, bool keep, bool nested, bool crash)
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
	int keepResult = keep
		? check_keep(&bitmap, smallView, largeView) : kPass;
	int nestedResult = nested
		? check_nested(&bitmap, smallView, largeView) : kPass;
	int crashResult = crash ? check_crash(&bitmap, largeView) : kPass;
	bitmap.Unlock();

	if (cacheResult == kFail || keepResult == kFail || nestedResult == kFail
		|| crashResult == kFail)
		return kFail;
	return std::max(std::max(cacheResult, keepResult),
		std::max(nestedResult, crashResult));
}


int
main(int argc, char** argv)
{
	bool cache = argc == 1 || strcmp(argv[1], "cache") == 0;
	bool keep = argc == 1 || strcmp(argv[1], "keep") == 0;
	bool nested = argc == 1 || strcmp(argv[1], "nested") == 0;
	bool crash = argc == 1 || strcmp(argv[1], "crash") == 0;
	if (argc > 2 || (!cache && !keep && !nested && !crash)) {
		fprintf(stderr, "usage: %s [cache | keep | nested | crash]\n", argv[0]);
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

	int result = run_checks(cache, keep, nested, crash);
	print_result(result);
	return result;
}
