/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file gradient_stops_test.cpp
	\brief Tests gradients with one color stop, with all of them at one offset,
		and without any.

	Every check first draws another gradient, in magenta, and covers it. A bad
	app_server then finds magenta, or whatever else is left on its stack, in the
	colors it didn't set. It only reads those, and writes nothing out of bounds.

	app_server adds stops at 0 and 255 to most gradients. It doesn't for lines,
	and for shapes in pictures, so these are used for the checks with stops. The
	lines are so wide that they fill the bitmap.

	As a control, gradients with two and more stops are compared with calculated
	values. Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientConic.h>
#include <GradientLinear.h>
#include <GradientRadial.h>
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

enum geometry {
	kVertical,
		// has its own code in app_server for rects
	kHorizontal,
	kDiagonal,
	kRadial,
	kConic,
	kGeometryCount
};

enum primitive {
	kLine,
	kRect,
	kPictureShape,
	kPictureRect
};

struct stop {
	float		offset;
	rgb_color	color;
};

static const char* const kGeometryNames[]
	= { "vertical", "horizontal", "diagonal", "radial", "conic" };
static const char* const kPrimitiveNames[]
	= { "line", "rect", "shape in picture", "rect in picture" };

static const rgb_color kBlack = { 0, 0, 0, 255 };
static const rgb_color kWhite = { 255, 255, 255, 255 };
static const rgb_color kRed = { 255, 0, 0, 255 };
static const rgb_color kBlue = { 0, 0, 255, 255 };
static const rgb_color kMagenta = { 255, 0, 255, 255 };
static const rgb_color kBackground = { 10, 200, 30, 255 };

static const stop kMagentaStops[] = { { 0, kMagenta }, { 255, kMagenta } };
static const stop kTwoStops[] = { { 0, kBlack }, { 255, kWhite } };
static const stop kThreeStops[]
	= { { 0, kBlack }, { 128, kRed }, { 255, kBlue } };
static const stop kHardEdge[]
	= { { 0, kRed }, { 100, kRed }, { 100, kBlue }, { 255, kBlue } };

// The gradients have 256 colors, and there is a pixel for each of them.
static const int32 kSize = 256;
static const BRect kBounds(0, 0, kSize - 1, kSize - 1);

// All of it takes about a second; the rest is for a Raspberry Pi under load.
static const bigtime_t kTimeout = 40 * 1000000LL;

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static int sChecks;
static int sFailedChecks;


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


static void
report(primitive what, geometry where, const char* stops, int wrong)
{
	sChecks++;
	if (wrong != 0)
		sFailedChecks++;
	printf("%s, %s, %s: %d wrong pixels: %s\n", kPrimitiveNames[what],
		kGeometryNames[where], stops, wrong, wrong == 0 ? "ok" : "WRONG");
	fflush(stdout);
}


/*!	A bitmap that is filled with a gradient. */
class Canvas {
public:
	Canvas(primitive what, geometry where, const stop* stops, int32 count)
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		sStep = kPrimitiveNames[what];
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		fBitmap.AddChild(fView);

		const bool inPicture = what >= kPictureShape;
		if (inPicture)
			fView->BeginPicture(new BPicture);

		fView->SetPenSize(kSize);
		_Fill(what, where, kMagentaStops, 2);
		fView->SetHighColor(kBackground);
		fView->FillRect(kBounds);
		_Fill(what, where, stops, count);

		BPicture* picture = NULL;
		if (inPicture) {
			picture = fView->EndPicture();
			if (picture == NULL) {
				check_server();
				finish(kCannotRun, "cannot record a picture");
			}
			fView->DrawPictureAsync(picture, B_ORIGIN);
		}
		fView->Sync();
		check_server();
		delete picture;
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	const uint8* Pixel(int32 x, int32 y) const
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

	bool Is(int32 x, int32 y, rgb_color color) const
	{
		const uint8* pixel = Pixel(x, y);
		return pixel[0] == color.blue && pixel[1] == color.green
			&& pixel[2] == color.red;
	}

	int CountOthers(rgb_color color) const
	{
		int count = 0;
		for (int32 y = 0; y < kSize; y++) {
			for (int32 x = 0; x < kSize; x++) {
				if (!Is(x, y, color))
					count++;
			}
		}
		return count;
	}

private:
	void _Fill(primitive what, geometry where, const stop* stops, int32 count)
	{
		// The center of a pixel, to get the first color, too.
		const BPoint center(128.5, 128.5);
		BGradientLinear linear(B_ORIGIN, BPoint(where == kVertical ? 0 : kSize,
			where == kHorizontal ? 0 : kSize));
		BGradientRadial radial(center, 128);
		BGradientConic conic(center, 0);
		BGradient& gradient = where == kRadial ? (BGradient&)radial
			: where == kConic ? (BGradient&)conic : (BGradient&)linear;
		for (int32 i = 0; i < count; i++)
			gradient.AddColor(stops[i].color, stops[i].offset);

		if (what == kLine) {
			fView->StrokeLine(BPoint(-10, kSize / 2),
				BPoint(kSize + 10, kSize / 2), gradient);
		} else if (what == kPictureShape) {
			BShape shape;
			shape.MoveTo(B_ORIGIN);
			shape.LineTo(BPoint(kSize, 0));
			shape.LineTo(BPoint(kSize, kSize));
			shape.LineTo(BPoint(0, kSize));
			shape.Close();
			fView->FillShape(&shape, gradient);
		} else
			fView->FillRect(kBounds, gradient);
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


/*!	One stop, and two stops at the same offset. The first color is used below
	that offset, and the last one from there on.
*/
static void
check_one_offset(primitive what, geometry where)
{
	// Shows which of the 256 colors a pixel gets: it has that value.
	const Canvas map(what, where, kTwoStops, 2);

	static const int32 kOffsets[] = { 0, 128, 255 };
	int wrongOne = 0;
	int wrongTwo = 0;
	for (int32 i = 0; i < 3; i++) {
		const stop stops[] = { { (float)kOffsets[i], kRed },
			{ (float)kOffsets[i], kBlue } };
		wrongOne += Canvas(what, where, stops, 1).CountOthers(kRed);

		const Canvas canvas(what, where, stops, 2);
		int32 atOffset = 0;
		for (int32 y = 0; y < kSize; y++) {
			for (int32 x = 0; x < kSize; x++) {
				const int32 index = map.Pixel(x, y)[0];
				if (index == kOffsets[i])
					atOffset++;
				if (!canvas.Is(x, y, index < kOffsets[i] ? kRed : kBlue))
					wrongTwo++;
			}
		}
		if (atOffset == 0) {
			finish(kCannotRun, "%s, %s: no pixel has the color at offset %d",
				sStep, kGeometryNames[where], (int)kOffsets[i]);
		}
	}
	report(what, where, "one stop", wrongOne);
	report(what, where, "stops at one offset", wrongTwo);
}


/*!	Nothing must be drawn. */
static void
check_no_stops(primitive what, geometry where)
{
	report(what, where, "no stops",
		Canvas(what, where, NULL, 0).CountOthers(kBackground));
}


/*!	BGradient lets this offset pass. */
static void
check_nan(geometry where)
{
	const stop stops[] = { { 0, kRed }, { (float)sqrt(-1.0), kRed },
		{ 255, kRed } };
	report(kRect, where, "an offset that is not a number",
		Canvas(kRect, where, stops, 3).CountOthers(kRed));
}


/*!	A vertical or horizontal gradient that must not change. */
static void
check_control(primitive what, geometry where, const char* name,
	const stop* stops, int32 count)
{
	// The colors are off by up to 3, because of the way they are rounded.
	const int32 kTolerance = 4;
	const Canvas canvas(what, where, stops, count);
	// The code for vertical rects has one color per row, the last one for the
	// row below the bitmap.
	const float scale = what == kRect && where == kVertical
		? 255.0 / kSize : 1;

	int wrong = 0;
	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			const float offset = (where == kVertical ? y : x) * scale;
			int32 i = 0;
			while (i < count - 2 && offset >= stops[i + 1].offset)
				i++;
			const rgb_color& from = stops[i].color;
			const rgb_color& to = stops[i + 1].color;
			const float part = (offset - stops[i].offset)
				/ (stops[i + 1].offset - stops[i].offset);

			const uint8* pixel = canvas.Pixel(x, y);
			if (fabs(from.blue + (to.blue - from.blue) * part - pixel[0])
					> kTolerance
				|| fabs(from.green + (to.green - from.green) * part - pixel[1])
					> kTolerance
				|| fabs(from.red + (to.red - from.red) * part - pixel[2])
					> kTolerance) {
				wrong++;
			}
		}
	}
	report(what, where, name, wrong);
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
	BApplication app("application/x-vnd.Renku-GradientStopsTest", &status);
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
	for (int32 i = 0; i < 4; i++) {
		const primitive what = i < 2 ? kLine : kRect;
		const geometry where = i % 2 == 0 ? kVertical : kHorizontal;
		check_control(what, where, "two stops", kTwoStops, 2);
		check_control(what, where, "three stops", kThreeStops, 3);
		check_control(what, where, "hard edge", kHardEdge, 4);
	}

	for (int32 i = 0; i < kGeometryCount; i++) {
		check_one_offset(kLine, (geometry)i);
		check_no_stops(kRect, (geometry)i);
	}
	check_one_offset(kRect, kHorizontal);
	check_one_offset(kRect, kRadial);
	check_one_offset(kPictureShape, kHorizontal);
	check_no_stops(kPictureRect, kVertical);
	check_no_stops(kPictureRect, kHorizontal);

	check_nan(kVertical);
	check_nan(kHorizontal);

	finish(sFailedChecks == 0 ? kPassed : kFailed, "%d of %d checks failed",
		sFailedChecks, sChecks);
	return kCannotRun;
}
