/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file scaled_drawing_test.cpp
	\brief Tests drawing in a view with a scale and an origin.

	Each check draws with SetScale(2), and then the same without a scale, but
	with all coordinates and sizes doubled. All pixels must be the same, and so
	must be the pen location after drawing a string. The scale may also be set
	in a picture, or in the view that plays it.

	Everything is drawn into bitmaps, nothing appears on screen. A bad
	app_server only draws at the wrong place, or with the wrong size.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <GradientRadial.h>
#include <GradientRadialFocus.h>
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

//!	Draws something, with all coordinates and sizes multiplied by \a k.
typedef void (*draw_function)(BView* view, float k);

enum picture_mode {
	kNoPicture,
	kScaleInPicture,
	kPictureInScaledView
};

struct scale_check {
	const char*		name;
	draw_function	draw;
	picture_mode	mode;
	bool			movesPen;
};

static const float kScale = 2;
static const BRect kBounds(0, 0, 199, 149);
static const BRect kViewFrame(37, 23, 186, 142);
static const uint8 kBackground = 0x40;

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


// #pragma mark - what is drawn


static BRect
test_rect(float k)
{
	return BRect(5 * k, 5 * k, 45 * k, 35 * k);
}


static void
add_colors(BGradient& gradient)
{
	gradient.AddColor(make_color(0, 0, 0), 0);
	gradient.AddColor(make_color(255, 255, 255), 255);
}


static void
draw_radial(BView* view, float k)
{
	BGradientRadial gradient(BPoint(25 * k, 20 * k), 20 * k);
	add_colors(gradient);
	view->FillRect(test_rect(k), gradient);
}


static void
draw_radial_focus(BView* view, float k)
{
	BGradientRadialFocus gradient(BPoint(25 * k, 20 * k), 20 * k,
		BPoint(25 * k, 20 * k));
	add_colors(gradient);
	view->FillRect(test_rect(k), gradient);
}


static void
fill_round_rect(BView* view, float k)
{
	BGradientLinear gradient(BPoint(5 * k, 5 * k), BPoint(45 * k, 35 * k));
	add_colors(gradient);
	view->FillRoundRect(test_rect(k), 10 * k, 10 * k, gradient);
}


static void
draw_with_delta(BView* view, float k)
{
	escapement_delta delta;
	delta.nonspace = 5 * k;
	delta.space = 8 * k;
	view->DrawString("A g", BPoint(25 * k, 30 * k), &delta);
}


static void
draw_shape(BView* view, float k)
{
	view->MovePenTo(25 * k, 30 * k);
	BShape shape;
	shape.MoveTo(BPoint(0, 0));
	shape.LineTo(BPoint(12 * k, 0));
	shape.LineTo(BPoint(12 * k, 12 * k));
	shape.Close();
	view->FillShape(&shape);
}


static void
draw_shape_in_pushed_state(BView* view, float k)
{
	view->PushState();
	draw_shape(view, k);
}


static void
draw_locations(BView* view, float k)
{
	const BPoint locations[2] = { BPoint(12 * k, 24 * k),
		BPoint(25 * k, 30 * k) };
	view->DrawString("Ag", locations, 2);
	view->DrawString("x");
}


//!	The state has a scale of 1, but gets the one of the state below.
static void
draw_in_pushed_state(BView* view, float k)
{
	view->PushState();
	view->SetOrigin(3 * k, 2 * k);
	view->DrawString("Ag", BPoint(25 * k, 30 * k));
	view->DrawString("x");
}


static const scale_check kChecks[] = {
	{ "rect with a radial gradient", draw_radial, kNoPicture, false },
	{ "rect with a radial focus gradient", draw_radial_focus, kNoPicture,
		false },
	{ "radial gradient in a picture", draw_radial, kScaleInPicture, false },
	{ "round rect with a gradient", fill_round_rect, kNoPicture, false },
	{ "string with a delta", draw_with_delta, kNoPicture, true },
	{ "string with a delta in a picture", draw_with_delta, kScaleInPicture,
		true },
	{ "string after a string with locations", draw_locations, kNoPicture,
		true },
	{ "string after a string in a pushed state", draw_in_pushed_state,
		kNoPicture, true },
	{ "shape in a pushed state", draw_shape_in_pushed_state, kNoPicture,
		false },
	{ "shape in a picture in a scaled view", draw_shape, kPictureInScaledView,
		false }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);


// #pragma mark -


/*!	A bitmap with what a check draws, either with a scale or with doubled
	coordinates.
*/
class Canvas {
public:
	Canvas(draw_function draw, bool scaled, picture_mode mode)
		:
		fBitmap(kBounds, B_RGB32, true)
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		BView* view = new BView(kViewFrame, "canvas", B_FOLLOW_NONE,
			B_WILL_DRAW);
		view->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(view);
		view->Sync();
		memset(fBitmap.Bits(), kBackground, fBitmap.BitsLength());

		// With the scale in the picture, the font size would be scaled twice.
		const float k = scaled ? 1 : kScale;
		view->SetFontSize(12 * k);

		if (mode != kNoPicture)
			view->BeginPicture(new BPicture);
		if (mode != kPictureInScaledView)
			_SetScale(view, scaled);

		draw(view, k);
		fPen = view->PenLocation();
		fPen.x *= kScale / k;
		fPen.y *= kScale / k;

		if (mode != kNoPicture) {
			BPicture* picture = view->EndPicture();
			if (picture == NULL) {
				check_server();
				finish(kCannotRun, "%s: cannot record a picture", sStep);
			}
			if (mode == kPictureInScaledView)
				_SetScale(view, scaled);
			else {
				view->SetScale(1);
				view->SetOrigin(0, 0);
			}
			view->DrawPicture(picture, B_ORIGIN);
			delete picture;
		}
		view->Sync();
		check_server();
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	int Pixel(int32 x, int32 y) const
	{
		return ((const uint8*)fBitmap.Bits())[y * fBitmap.BytesPerRow()
			+ x * 4];
	}

	//!	The pen location, in the doubled coordinates.
	BPoint Pen() const
	{
		return fPen;
	}

private:
	static void _SetScale(BView* view, bool scaled)
	{
		view->SetOrigin(10, 6);
		view->SetScale(scaled ? kScale : 1);
	}

private:
	BBitmap	fBitmap;
	BPoint	fPen;
};


static bool
run_check(const scale_check& check)
{
	sStep = check.name;
	Canvas expected(check.draw, false, kNoPicture);
	Canvas scaled(check.draw, true, check.mode);

	bool drawn = false;
	int wrong = 0;
	int firstX = 0;
	int firstY = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const int value = expected.Pixel(x, y);
			drawn |= value != kBackground;
			// Everything is gray. Allow for rounding at smooth edges.
			if (abs(scaled.Pixel(x, y) - value) > 4 && wrong++ == 0) {
				firstX = x;
				firstY = y;
			}
		}
	}
	const BPoint pen = scaled.Pen();
	const BPoint expectedPen = expected.Pen();
	if (!drawn || (check.movesPen && expectedPen.x <= 25 * kScale))
		finish(kCannotRun, "%s: nothing was drawn without a scale", sStep);

	const bool penWrong = check.movesPen
		&& (fabs(pen.x - expectedPen.x) > 0.01
			|| fabs(pen.y - expectedPen.y) > 0.01);

	if (penWrong) {
		printf("%s: WRONG, pen at %g, %g instead of %g, %g\n", sStep,
			pen.x / kScale, pen.y / kScale, expectedPen.x / kScale,
			expectedPen.y / kScale);
	} else if (wrong > 0) {
		printf("%s: WRONG, %d pixels, the first at %d, %d is %d instead of "
			"%d\n", sStep, wrong, firstX, firstY, scaled.Pixel(firstX, firstY),
			expected.Pixel(firstX, firstY));
	} else
		printf("%s: ok\n", sStep);
	fflush(stdout);
	return !penWrong && wrong == 0;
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
	BApplication app("application/x-vnd.Renku-ScaledDrawingTest", &status);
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
	int failed = 0;
	for (int32 i = 0; i < kCheckCount; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)kCheckCount);
	return kCannotRun;
}
