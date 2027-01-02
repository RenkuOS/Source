/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file scaled_composite_test.cpp
	\brief Tests the picture and the speed of scaled B_ALPHA_COMPOSITE bitmaps.

	app_server has a fast path for B_FILTER_BITMAP_BILINEAR with B_PIXEL_ALPHA
	and B_ALPHA_COMPOSITE, which must draw the same as its generic path. A view
	transform always takes the generic path. So everything is drawn twice: as it
	is, and one pixel further left with a transform that moves it back. A few
	pixels are also compared with values calculated by hand.

	The pixel checks pass without the fast path, too. Only the speed check then
	fails, since both ways of drawing are the same.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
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

struct check {
	const char*	name;
	int32		width;
	int32		height;
	color_space	space;
	BRect		from;
	BRect		to;
	uint32		background;
	bool		subpixelPrecise;
	bool		clipped;
};

static const uint32 kOpaque = 0xff204060;
static const uint32 kTranslucent = 0x80204060;
static const uint32 kClear = 0;

static const BRect kAll48(0, 0, 47, 47);
static const BRect kAll72(0, 0, 71, 71);
static const BRect kTo72(10, 10, 81, 81);

static const check kChecks[] = {
	{ "up, on opaque", 48, 48, B_RGBA32, kAll48, kTo72, kOpaque, false,
		false },
	{ "up, on translucent", 48, 48, B_RGBA32, kAll48, kTo72, kTranslucent,
		false, false },
	{ "up, on clear", 48, 48, B_RGBA32, kAll48, kTo72, kClear, false, false },
	{ "up, B_RGB32", 48, 48, B_RGB32, kAll48, kTo72, kOpaque, false, false },
	{ "up, clipped", 48, 48, B_RGBA32, kAll48, kTo72, kOpaque, false, true },
	{ "down", 72, 72, B_RGBA32, kAll72, BRect(10, 10, 57, 45), kOpaque, false,
		false },
	{ "inner part", 40, 40, B_RGBA32, BRect(10, 10, 29, 29),
		BRect(10, 10, 69, 69), kOpaque, false, false },
	{ "part at the end", 40, 40, B_RGBA32, BRect(30, 30, 39, 39),
		BRect(10, 10, 69, 69), kOpaque, false, false },
	{ "beyond the bitmap", 20, 20, B_RGBA32, BRect(-5, -5, 24, 24),
		BRect(10, 10, 99, 99), kOpaque, false, false },
	{ "fractional source", 36, 36, B_RGBA32, BRect(2.5, 2.5, 20.5, 20.5),
		BRect(10, 10, 59, 59), kOpaque, true, false },
	{ "fractional destination", 36, 36, B_RGBA32, BRect(0, 0, 35, 35),
		BRect(10.5, 10.25, 81.5, 81.25), kOpaque, true, false },
	{ "one pixel", 1, 1, B_RGBA32, BRect(0, 0, 0, 0), BRect(10, 10, 49, 49),
		kOpaque, false, false },
	{ "one row", 16, 1, B_RGBA32, BRect(0, 0, 15, 0), BRect(10, 10, 57, 14),
		kOpaque, false, false },
	{ "one column", 1, 16, B_RGBA32, BRect(0, 0, 0, 15), BRect(10, 10, 14, 57),
		kOpaque, false, false },
	{ "scale 10000", 4, 4, B_RGBA32, BRect(0, 0, 3, 3),
		BRect(-20000, -20000, 19999, 19999), kOpaque, false, false }
};

// of 255
static const int32 kTolerance = 2;

// The fast path needs about 40 % of the time of the generic one on the
// development machine, or 55 % if the compiler does not vectorize it. Without
// it, both take the same time.
static const int32 kMaxPercent = 70;

static const int32 kDrawCount = 500;
static const int32 kRounds = 10;

// All of it takes about a second; the rest is for a Raspberry Pi under load.
static const bigtime_t kTimeout = 60 * 1000000LL;

static const BRect kBounds(0, 0, 127, 127);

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


static uint8*
pixel_at(const BBitmap& bitmap, int32 x, int32 y)
{
	return (uint8*)bitmap.Bits() + y * bitmap.BytesPerRow() + x * 4;
}


/*!	Random colors, with a random alpha that is often 0 or 255. */
static void
fill_random(BBitmap& bitmap)
{
	if (bitmap.InitCheck() != B_OK)
		finish(kCannotRun, "%s: cannot create a bitmap", sStep);

	srand(1);
	for (int32 y = 0; y <= bitmap.Bounds().IntegerHeight(); y++) {
		for (int32 x = 0; x <= bitmap.Bounds().IntegerWidth(); x++) {
			uint8* pixel = pixel_at(bitmap, x, y);
			for (int32 i = 0; i < 4; i++)
				pixel[i] = (rand() >> 4) & 0xff;
			const int32 kind = (rand() >> 4) % 8;
			if (kind == 0)
				pixel[3] = 0;
			else if (kind < 3)
				pixel[3] = 255;
		}
	}
	// the only one of a bitmap of one pixel has to be visible
	pixel_at(bitmap, 0, 0)[3] = 200;
}


/*!	A bitmap to draw into. */
class Canvas {
public:
	Canvas(uint32 background, bool subpixelPrecise = false)
		:
		fBitmap(kBounds, B_RGBA32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE,
			B_WILL_DRAW | (subpixelPrecise ? B_SUBPIXEL_PRECISE : 0)))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "%s: cannot create a bitmap", sStep);
		uint32* bits = (uint32*)fBitmap.Bits();
		for (int32 i = 0; i < fBitmap.BitsLength() / 4; i++)
			bits[i] = background;
		fView->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(fView);
		fView->SetDrawingMode(B_OP_ALPHA);
		fView->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void Clip(BRegion* region)
	{
		fView->ConstrainClippingRegion(region);
	}

	/*!	Draws \a count times. With \a generic, app_server can't use its fast
		path. Returns the time in microseconds.
	*/
	bigtime_t Draw(const BBitmap& source, BRect from, BRect to, bool generic,
		int32 count = 1)
	{
		if (generic) {
			BAffineTransform transform;
			transform.TranslateBy(1, 0);
			fView->SetTransform(transform);
			to.OffsetBy(-1, 0);
		}
		fView->Sync();

		const bigtime_t start = system_time();
		for (int32 i = 0; i < count; i++)
			fView->DrawBitmapAsync(&source, from, to, B_FILTER_BITMAP_BILINEAR);
		fView->Sync();
		const bigtime_t time = system_time() - start;
		check_server();
		return time;
	}

	const uint8* Pixel(int32 x, int32 y) const
	{
		return pixel_at(fBitmap, x, y);
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


static bool
run_check(const check& which)
{
	sStep = which.name;
	BBitmap source(BRect(0, 0, which.width - 1, which.height - 1), which.space);
	fill_random(source);

	Canvas canvas(which.background, which.subpixelPrecise);
	Canvas expected(which.background, which.subpixelPrecise);
	if (which.clipped) {
		// also begins and ends within the destination
		BRegion clipping(BRect(12, 12, 30, 20));
		clipping.Include(BRect(40, 12, 60, 20));
		clipping.Include(BRect(15, 21, 33, 50));
		clipping.Include(BRect(35, 21, 90, 50));
		canvas.Clip(&clipping);
		expected.Clip(&clipping);
	}
	canvas.Draw(source, which.from, which.to, false);
	expected.Draw(source, which.from, which.to, true);

	int32 drawn = 0;
	int32 wrong = 0;
	int32 maxDifference = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const uint8* a = canvas.Pixel(x, y);
			const uint8* b = expected.Pixel(x, y);
			if (memcmp(b, &which.background, 4) != 0)
				drawn++;
			int32 difference = 0;
			for (int32 i = 0; i < 4; i++)
				difference = max_c(difference, abs(a[i] - b[i]));
			if (difference > kTolerance)
				wrong++;
			maxDifference = max_c(maxDifference, difference);
		}
	}

	const bool ok = wrong == 0 && drawn > 0;
	printf("%s: %d pixels drawn, %d wrong, by up to %d (allowed: %d): %s\n",
		sStep, (int)drawn, (int)wrong, (int)maxDifference, (int)kTolerance,
		ok ? "ok" : "WRONG");
	fflush(stdout);
	return ok;
}


static bool
is_pixel(const Canvas& canvas, int32 x, int32 y, int32 gray, int32 alpha)
{
	const uint8* pixel = canvas.Pixel(x, y);
	bool ok = abs(pixel[3] - alpha) <= kTolerance;
	for (int32 i = 0; i < 3; i++)
		ok = ok && abs(pixel[i] - gray) <= kTolerance;
	if (!ok) {
		printf("%s: pixel %d, %d is %d %d %d, alpha %d, expected %d, alpha "
			"%d\n", sStep, (int)x, (int)y, pixel[0], pixel[1], pixel[2],
			pixel[3], (int)gray, (int)alpha);
	}
	return ok;
}


/*!	Compares with values that are not from app_server. */
static bool
run_calculated_check()
{
	sStep = "calculated";
	bool ok = true;

	// The centers of the 4 pixels are at -0.25, 0.25, 0.75 and 1.25 of the 2
	// source pixels, and nothing is blended in from outside of them.
	static const uint8 kSource[2][2] = { { 0, 200 }, { 100, 40 } };
	static const uint8 kExpected[4][4] = {
		{ 0, 50, 150, 200 },
		{ 25, 59, 126, 160 },
		{ 75, 76, 79, 80 },
		{ 100, 85, 55, 40 }
	};
	BBitmap source(BRect(0, 0, 1, 1), B_RGBA32);
	if (source.InitCheck() != B_OK)
		finish(kCannotRun, "%s: cannot create a bitmap", sStep);
	for (int32 i = 0; i < 4; i++) {
		uint8* pixel = pixel_at(source, i % 2, i / 2);
		memset(pixel, kSource[i / 2][i % 2], 3);
		pixel[3] = 255;
	}
	Canvas scaled(kOpaque);
	scaled.Draw(source, source.Bounds(), BRect(10, 10, 13, 13), false);
	for (int32 i = 0; i < 16; i++) {
		ok &= is_pixel(scaled, 10 + i % 4, 10 + i / 4, kExpected[i / 4][i % 4],
			255);
	}

	// Gray 200 with alpha 128, over gray 100 with an alpha of 255, 128 and 0.
	// For 128, the alpha is 128 + 128 * 127 / 255 = 191, and the color is
	// (200 * 128 + 100 * 128 * 127 / 255) / 191 = 167.
	static const uint32 kBackgrounds[3]
		= { 0xff646464, 0x80646464, 0x00646464 };
	static const uint8 kColors[3] = { 150, 167, 200 };
	static const uint8 kAlphas[3] = { 255, 191, 128 };
	for (int32 i = 0; i < 4; i++) {
		uint8* pixel = pixel_at(source, i % 2, i / 2);
		memset(pixel, 200, 3);
		pixel[3] = 128;
	}
	for (int32 i = 0; i < 3; i++) {
		Canvas blended(kBackgrounds[i]);
		blended.Draw(source, source.Bounds(), BRect(10, 10, 13, 13), false);
		ok &= is_pixel(blended, 11, 12, kColors[i], kAlphas[i]);
	}

	printf("%s: %s\n", sStep, ok ? "ok" : "WRONG");
	fflush(stdout);
	return ok;
}


/*!	Prints the time for a bitmap of \a size pixels scaled to \a scaledSize,
	and for an unscaled one of that size. Returns the time of the direct drawing
	in percent of the generic one.
*/
static int32
measure(int32 size, int32 scaledSize)
{
	sStep = "speed";
	BBitmap source(BRect(0, 0, size - 1, size - 1), B_RGBA32);
	BBitmap unscaledSource(BRect(0, 0, scaledSize - 1, scaledSize - 1),
		B_RGBA32);
	fill_random(source);
	fill_random(unscaledSource);
	Canvas canvas(kOpaque);
	Canvas genericCanvas(kOpaque);
	const BRect to(10, 10, 10 + scaledSize - 1, 10 + scaledSize - 1);

	// The shortest times, since other threads may get in between.
	bigtime_t direct = B_INFINITE_TIMEOUT;
	bigtime_t generic = B_INFINITE_TIMEOUT;
	bigtime_t unscaled = B_INFINITE_TIMEOUT;
	for (int32 i = 0; i < kRounds; i++) {
		// not within min_c(), which would draw twice
		bigtime_t time = canvas.Draw(source, source.Bounds(), to, false,
			kDrawCount);
		direct = min_c(direct, time);
		time = genericCanvas.Draw(source, source.Bounds(), to, true,
			kDrawCount);
		generic = min_c(generic, time);
		time = canvas.Draw(unscaledSource, unscaledSource.Bounds(), to, false,
			kDrawCount);
		unscaled = min_c(unscaled, time);
	}

	const int32 percent = generic > 0 ? direct * 100 / generic : 100;
	printf("%d to %d pixels: %.2f us per bitmap, generic %.2f us (%d %%), "
		"unscaled %.2f us\n", (int)size, (int)scaledSize,
		(double)direct / kDrawCount, (double)generic / kDrawCount, (int)percent,
		(double)unscaled / kDrawCount);
	fflush(stdout);
	return percent;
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
	BApplication app("application/x-vnd.Renku-ScaledCompositeTest", &status);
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
	int failed = run_calculated_check() ? 0 : 1;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}

	// Only printed: for a smaller result, filtering the source rows prevails.
	measure(72, 48);
	const bool fast = measure(48, 72) <= kMaxPercent;
	printf("speed of 48 to 72 pixels: %s (expected at most %d %%)\n",
		fast ? "ok" : "TOO SLOW", (int)kMaxPercent);
	if (!fast)
		failed++;

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count + 2);
	return kCannotRun;
}
