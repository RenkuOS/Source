/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file misplaced_gradients_test.cpp
	\brief Tests where gradients are drawn, and that app_server frees them.

	- A line so wide that it fills the view must look like a filled rect with
	  the same gradient, wherever the view is, with an origin and a scale, too.
	- A picture must look like the same calls drawn directly.
	- app_server must not grow with every gradient without a type, nor with
	  every playback of a line with a gradient. The code that leaked them is in
	  the libbe.so that app_server uses.

	Everything is drawn into bitmaps, nothing appears on screen. An unfixed
	app_server only draws wrong colors, and leaks less than 100 MB.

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
#include <Picture.h>
#include <Polygon.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum primitive {
	kLine,
	kFillRect,
	kStrokeRect,
	kStrokePolygon,
	kFillShape
};

struct placement {
	const char*	name;
	BPoint		viewOffset;
	BPoint		origin;
	float		scale;
};

static const placement kPlacements[] = {
	{ "view at 0, 0", BPoint(0, 0), BPoint(0, 0), 1 },
	{ "view at an offset", BPoint(37, 23), BPoint(0, 0), 1 },
	{ "offset, origin and scale", BPoint(37, 23), BPoint(10, 6), 2 }
};

static const rgb_color kBlack = { 0, 0, 0, 255 };
static const rgb_color kWhite = { 255, 255, 255, 255 };

static const BRect kBounds(0, 0, 199, 149);
static const BRect kViewFrame(0, 0, 119, 89);
static const uint8 kBackground = 0x40;

// A gradient without a type and with this many stops takes at least 1800 bytes,
// in 32 bit, too: 12 for each stop, and its pointer. All of them take 9 MB.
static const int32 kLeakStops = 150;
static const int32 kLeakCount = 5000;
static const int64 kMaxGrowth = 4 * 1024 * 1024;

// All of it takes a few seconds; the rest is for a Raspberry Pi under load.
static const bigtime_t kTimeout = 50 * 1000000LL;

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


/*!	A bitmap with one primitive, drawn into a child view. */
class Canvas {
public:
	Canvas(primitive what, const BGradient& gradient, const placement& where,
			bool inPicture)
		:
		fBitmap(kBounds, B_RGB32, true)
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		BView* view = new BView(kViewFrame.OffsetByCopy(where.viewOffset),
			"canvas", B_FOLLOW_NONE, B_WILL_DRAW);
		fBitmap.AddChild(view);
		view->Sync();
		memset(fBitmap.Bits(), kBackground, fBitmap.BitsLength());

		if (inPicture)
			view->BeginPicture(new BPicture);

		view->PushState();
		view->SetOrigin(where.origin);
		view->SetScale(where.scale);
		_Draw(view, what, gradient, where.scale);
		view->PopState();

		BPicture* picture = NULL;
		if (inPicture) {
			picture = view->EndPicture();
			if (picture == NULL) {
				check_server();
				finish(kCannotRun, "cannot record a picture");
			}
			view->DrawPictureAsync(picture, B_ORIGIN);
		}
		view->Sync();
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

private:
	static void _Draw(BView* view, primitive what, const BGradient& gradient,
		float scale)
	{
		const BRect rect(5, 5, 45, 35);
		view->SetPenSize(3);

		if (what == kLine) {
			view->SetPenSize(200);
			view->StrokeLine(BPoint(-50, 20), BPoint(150, 20), gradient);
		} else if (what == kFillRect) {
			// The last pixel is part of a rect, but not of a line.
			view->FillRect(BRect(-50, -80, 150 - 1 / scale, 120 - 1 / scale),
				gradient);
		} else if (what == kStrokeRect) {
			view->StrokeRect(rect, gradient);
		} else if (what == kStrokePolygon) {
			const BPoint points[] = { rect.LeftTop(), rect.RightTop(),
				rect.RightBottom(), rect.LeftBottom() };
			BPolygon polygon(points, 4);
			view->StrokePolygon(&polygon, true, gradient);
		} else {
			BShape shape;
			shape.MoveTo(rect.LeftTop());
			shape.LineTo(rect.RightTop());
			shape.LineTo(rect.RightBottom());
			shape.LineTo(rect.LeftBottom());
			shape.Close();
			view->FillShape(&shape, gradient);
		}
	}

private:
	BBitmap	fBitmap;
};


/*!	Compares two bitmaps. The expected one has to have both ends of the
	gradient, otherwise it would prove nothing.
*/
static void
check_same(const char* name, const char* where, const Canvas& canvas,
	const Canvas& expected)
{
	int wrong = 0;
	int firstX = 0;
	int firstY = 0;
	bool black = false;
	bool white = false;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const int value = expected.Pixel(x, y)[0];
			black |= value < 16;
			white |= value > 240;
			// The gradient is gray. A step of it is 1, allow for rounding.
			if (abs(canvas.Pixel(x, y)[0] - value) > 3 && wrong++ == 0) {
				firstX = x;
				firstY = y;
			}
		}
	}
	if (!black || !white)
		finish(kCannotRun, "%s, %s: the gradient is not visible", name, where);

	sChecks++;
	if (wrong == 0)
		printf("%s, %s: ok\n", name, where);
	else {
		sFailedChecks++;
		printf("%s, %s: WRONG, %d pixels, the first at %d, %d is %d instead of "
			"%d\n", name, where, wrong, firstX, firstY,
			canvas.Pixel(firstX, firstY)[0], expected.Pixel(firstX, firstY)[0]);
	}
	fflush(stdout);
}


/*!	Draws \a what, and compares it with \a expected, drawn directly. */
static void
check(const char* name, primitive what, bool inPicture, primitive expected,
	const placement& where)
{
	sStep = name;
	BGradientLinear gradient(BPoint(5, 5), BPoint(45, 35));
	gradient.AddColor(kBlack, 0);
	gradient.AddColor(kWhite, 255);
	check_same(name, where.name, Canvas(what, gradient, where, inPicture),
		Canvas(expected, gradient, where, false));
}


static int64
server_memory()
{
	int64 size = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(sServer, &cookie, &info) == B_OK)
		size += info.ram_size;
	if (size == 0) {
		check_server();
		finish(kCannotRun, "cannot get the memory use of app_server");
	}
	return size;
}


/*!	Draws the \a picture many times, or a gradient without a type if there is
	none, and checks that app_server doesn't grow.
*/
static void
check_leak(const char* name, BView* view, const BPicture* picture,
	const BGradient& gradient)
{
	sStep = name;
	int64 before = 0;
	// The first tenth is there to fill the caches of app_server.
	for (int32 i = -kLeakCount / 10; i < kLeakCount; i++) {
		if (i == 0) {
			view->Sync();
			before = server_memory();
		}
		if (picture != NULL)
			view->DrawPictureAsync(picture, B_ORIGIN);
		else
			view->FillRect(BRect(0, 0, 9, 9), gradient);
	}
	view->Sync();
	check_server();
	const int64 growth = server_memory() - before;

	sChecks++;
	if (growth > kMaxGrowth)
		sFailedChecks++;
	printf("%s, %d times: app_server grew by %d KB, %d are allowed: %s\n", name,
		(int)kLeakCount, (int)(growth / 1024), (int)(kMaxGrowth / 1024),
		growth > kMaxGrowth ? "WRONG" : "ok");
	fflush(stdout);
}


static void
check_leaks()
{
	BBitmap bitmap(kBounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(kBounds, "leaks", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);

	BGradient plain;
	BGradientLinear linear(BPoint(0, 0), BPoint(9, 9));
	for (int32 i = 0; i < kLeakStops; i++) {
		plain.AddColor(kBlack, i);
		linear.AddColor(kBlack, i);
	}
	check_leak("gradient without a type", view, NULL, plain);

	view->BeginPicture(new BPicture);
	view->StrokeLine(BPoint(0, 0), BPoint(9, 9), linear);
	BPicture* picture = view->EndPicture();
	if (picture == NULL) {
		check_server();
		finish(kCannotRun, "cannot record a picture");
	}
	check_leak("line in a picture", view, picture, linear);
	delete picture;
	bitmap.Unlock();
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
	BApplication app("application/x-vnd.Renku-MisplacedGradientsTest", &status);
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
	for (int32 i = 0; i < 3; i++)
		check("line", kLine, false, kFillRect, kPlacements[i]);

	const placement& where = kPlacements[2];
	check("line in a picture", kLine, true, kFillRect, where);
	check("filled rect in a picture", kFillRect, true, kFillRect, where);
	check("filled shape in a picture", kFillShape, true, kFillShape, where);
	check("stroked rect in a picture", kStrokeRect, true, kStrokeRect, where);
	check("stroked polygon in a picture", kStrokePolygon, true, kStrokePolygon,
		where);
	check_leaks();

	finish(sFailedChecks == 0 ? kPassed : kFailed, "%d of %d checks failed",
		sFailedChecks, sChecks);
	return kCannotRun;
}
