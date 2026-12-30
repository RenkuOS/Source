/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file odd_numbers_test.cpp
	\brief Tests that drawing with odd numbers does not block app_server.

	Draws with NaN, infinite, huge, negative and zero values into a bitmap, and
	waits for app_server after each call. In the end, a normal drawing has to
	look the same as before. Opens no window.

	A bad app_server never answers after the first call, and the desktop is
	stuck; the test then ends by itself. It leaves out what could make such an
	app_server write out of bounds or use up the memory: huge pens and slanted
	lines, and scaled bitmaps and gradients with odd rects.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

// A single call takes some ms, a slow machine under load is no hang.
static const bigtime_t kTimeout = 10 * 1000000LL;

static team_id sServer = -1;
static int32 sFinished;
static int32 sStep;
static const char* sName = "the start";
static float sValue;


// Exits at once: a main thread waiting for app_server blocks a regular exit.
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	while (atomic_add(&sFinished, 1) != 0)
		snooze(1000000);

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


static status_t
watchdog(void*)
{
	int32 step = -1;
	bigtime_t start = 0;
	while (true) {
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0) {
			finish(kFailed, "app_server crashed after %s, %g", sName, sValue);
		}
		if (atomic_get(&sStep) != step) {
			step = atomic_get(&sStep);
			start = system_time();
		} else if (system_time() - start > kTimeout) {
			finish(kFailed, "no answer from app_server after %s, %g", sName,
				sValue);
		}
		snooze(100000);
	}
	return B_OK;
}


static void
next_step(const char* name, float value)
{
	sName = name;
	sValue = value;
	atomic_add(&sStep, 1);
}


static void
curved_shape(BView* view, float value)
{
	BPoint points[3] = { BPoint(20, 20), BPoint(value, 20), BPoint(80, 80) };
	BShape shape;
	shape.MoveTo(BPoint(20, 80));
	shape.BezierTo(points);
	view->FillShape(&shape);
}


// The first one has to be endless in a bad app_server.
static const char* const kCalls[] = { "curved shape", "bezier", "round rect",
	"ellipse, arc and rect", "pen size", "transformed text" };


static void
draw_odd(BView* view, int32 call, float value)
{
	const BRect rect(10, 10, value, 50);
	BPoint points[4] = { BPoint(20, 80), BPoint(20, 20), BPoint(value, 20),
		BPoint(80, 80) };

	switch (call) {
		case 0:
			curved_shape(view, value);
			break;
		case 1:
			view->StrokeBezier(points);
			view->FillBezier(points);
			break;
		case 2:
			view->FillRoundRect(BRect(10, 10, 80, 40), value, value);
			view->StrokeRoundRect(BRect(10, 10, 80, 40), value, value);
			break;
		case 3:
			view->FillEllipse(rect);
			view->StrokeEllipse(rect);
			view->FillArc(rect, 0, 270);
			view->StrokeArc(rect, 0, 270);
			view->FillRect(rect);
			break;
		case 4:
			view->SetPenSize(value);
			view->SetLineMode(B_ROUND_CAP, B_ROUND_JOIN);
			view->StrokeLine(BPoint(20, 20), BPoint(60, 60));
			break;
		case 5:
			view->SetFontSize(60);
			view->SetTransform(BAffineTransform(value, 0, 0, value, 0, 0));
			view->DrawString("O", BPoint(20, 80));
			break;
	}
}


static void
draw_reference(BView* view)
{
	view->FillRect(view->Bounds(), B_SOLID_LOW);
	curved_shape(view, 150);
	view->StrokeRoundRect(BRect(100, 10, 180, 60), 10, 15);
	view->FillEllipse(BRect(110, 60, 170, 90));
	view->StrokeArc(BRect(5, 5, 60, 60), 30, 200);
	view->DrawString("odd", BPoint(120, 40));
	view->MovePenTo(B_ORIGIN);
		// shapes are drawn relative to the pen
	view->Sync();
}


//!	Whether a shape that ends far to the right is drawn on that side only.
static bool
check_far_edge(BView* view, const BBitmap& bitmap, float value)
{
	next_step("far edge", value);
	view->FillRect(view->Bounds(), B_SOLID_LOW);
	BShape shape;
	shape.MoveTo(BPoint(10, 10));
	shape.LineTo(BPoint(value, 10));
	shape.LineTo(BPoint(value, 20));
	shape.LineTo(BPoint(10, 20));
	shape.Close();
	view->FillShape(&shape);
	view->Sync();
	const uint8* row = (const uint8*)bitmap.Bits() + 15 * bitmap.BytesPerRow();
	const bool passed = row[5 * 4] == 255 && row[190 * 4] == 0;
	printf("far edge, %g: %s\n", value, passed ? "ok" : "WRONG pixels");
	return passed;
}


//!	Whether a glyph looks the same with two equal angles.
static bool
check_rotation(float value, float equal)
{
	next_step("font rotation", value);
	BShape shapes[2];
	BFont font(be_plain_font);
	for (int32 i = 0; i < 2; i++) {
		BShape* shape = &shapes[i];
		font.SetRotation(i == 0 ? value : equal);
		font.GetGlyphShapes("L", 1, &shape);
	}
	const bool passed = shapes[1].Bounds().Width() > 0
		&& shapes[0].Bounds() == shapes[1].Bounds();
	printf("font rotation, %g: %s\n", value, passed ? "ok" : "WRONG shape");
	return passed;
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-OddNumbersTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	sServer = BPrivate::AppServerLink().TargetTeam();
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	BBitmap bitmap(BRect(0, 0, 199, 99), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(bitmap.Bounds(), "view", B_FOLLOW_NONE,
		B_SUBPIXEL_PRECISE);
	bitmap.AddChild(view);
	bitmap.Lock();

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	draw_reference(view);
	BBitmap reference(&bitmap);
	if (reference.InitCheck() != B_OK)
		finish(kCannotRun, "cannot copy the bitmap");

	const float kValues[] = { NAN, 0, -1, INFINITY, -INFINITY, 1e10, 1e17,
		1e30, FLT_MAX };
	const int32 kValueCount = sizeof(kValues) / sizeof(kValues[0]);
	for (size_t i = 0; i < sizeof(kCalls) / sizeof(kCalls[0]); i++) {
		// see above: no huge pens, and no lines with infinite coordinates
		const int32 count = i == 4 ? 5 : i == 5 ? 2 : kValueCount;
		for (int32 k = 0; k < count; k++) {
			next_step(kCalls[i], kValues[k]);
			view->PushState();
			draw_odd(view, i, kValues[k]);
			view->PopState();
			view->Sync();
		}
		printf("%s: ok\n", kCalls[i]);
	}

	int32 failed = 0;
	for (int32 k = 5; k < kValueCount; k++)
		failed += check_far_edge(view, bitmap, kValues[k]) ? 0 : 1;
	failed += check_rotation(-90, 270) ? 0 : 1;
	failed += check_rotation(NAN, 0) ? 0 : 1;
	failed += check_rotation(360e6, 0) ? 0 : 1;

	next_step("normal drawing", 0);
	draw_reference(view);
	const bool same = memcmp(bitmap.Bits(), reference.Bits(),
		bitmap.BitsLength()) == 0;
	printf("normal drawing: %s\n", same ? "ok" : "WRONG, looks different");
	bitmap.Unlock();

	if (failed > 0 || !same)
		finish(kFailed, "see above");
	finish(kPassed, "all checks passed");
	return kCannotRun;
}
