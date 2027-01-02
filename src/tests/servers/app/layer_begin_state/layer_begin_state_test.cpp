/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file layer_begin_state_test.cpp
	\brief Tests that a layer is drawn in the state the view had when it began.

	app_server records what is drawn in a layer, and plays it when the layer
	ends. A bad one uses the state the view has by then: a new color also
	applies to what was drawn before, and TranslateBy() is applied twice.

	Each check draws into a bitmap, and again with a part of it in a layer. Both
	must give the same picture, also after the layer. All edges are on whole
	pixels: layers have no subpixel antialiasing.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <OS.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed, kFailed, kCannotRun };

static const bigtime_t kTimeout = 30 * 1000000LL;	// plenty for a slow Pi
static const BRect kBounds(0, 0, 119, 79);
static const int kTolerance = 6;	// for rounding when a layer is blended
static const rgb_color kRed = { 220, 20, 30, 255 };
static const rgb_color kGreen = { 20, 180, 40, 255 };
static const rgb_color kBlue = { 10, 40, 230, 255 };

static const char* const kChecks[] = { "high color", "high color, opacity 128",
	"low color", "UI color", "pen size", "font size", "pattern", "origin",
	"scale", "TranslateBy()", "RotateBy()", "nested layers", "pushed state",
	"state popped in the layer", "state pushed in the layer, clipping",
	"clip mask" };
enum { kHighColor, kOpacity, kLowColor, kUIColor, kPenSize, kFontSize, kPattern,
	kOrigin, kScale, kTranslate, kRotate, kNested, kPushed, kPopInLayer,
	kPushInLayer, kClipMask, kCheckCount };

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* message)
{
	printf("%s: %s (%s)\n", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN", message, sStep);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (bigtime_t time = 0; time < kTimeout; time += 100000) {
		snooze(100000);

		// By default, debug_server keeps a crashed app_server in a debugger.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0)
			finish(sFailResult, "app_server has crashed");
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


//!	Draws what shows the state in question, in one of five places in a row.
static void
mark(BView* view, int32 check, int32 place)
{
	const float left = 6 + place * 22;
	if (check == kPenSize)
		view->StrokeLine(BPoint(left, 18), BPoint(left + 15, 18));
	else if (check == kFontSize)
		view->DrawString("Ag", BPoint(left, 25));
	else {
		view->FillRect(BRect(left, 10, left + 15, 25),
			check == kLowColor ? B_SOLID_LOW : check == kPattern && place < 2
				? B_MIXED_COLORS : B_SOLID_HIGH);
	}
}


static void
begin_layer(BView* view, uint8 opacity)
{
	if (opacity != 0)
		view->BeginLayer(opacity);

	// The layer gets a bitmap as large as the view. Its size is not tested.
	view->FillRect(BRect(0, 0, 1, 1));
	view->FillRect(BRect(118, 78, 119, 79));
}


//!	Draws a check, with a layer if the \a opacity is not 0.
static void
draw(BView* view, int32 check, uint8 opacity)
{
	view->SetHighColor(kRed);
	view->SetLowColor(kGreen);
	view->SetPenSize(2);
	BFont font(be_plain_font);
	font.SetSize(10);
	font.SetFlags(B_DISABLE_ANTIALIASING);
	view->SetFont(&font);

	if (check == kPattern)
		mark(view, check, 0);
	else if (check == kPushed || check == kPopInLayer) {
		view->PushState();
		view->SetHighColor(kBlue);
	} else if (check == kClipMask) {
		// The edges are not on anything that is drawn.
		BShape shape;
		shape.MoveTo(BPoint(-10, -10));
		shape.LineTo(BPoint(69, -10));
		shape.LineTo(BPoint(69, 70));
		shape.LineTo(BPoint(-10, 70));
		view->ClipToShape(&shape);
	}

	begin_layer(view, opacity);
	mark(view, check, 1);

	if (check == kLowColor)
		view->SetLowColor(kBlue);
	else if (check == kUIColor)
		view->SetHighUIColor(B_SUCCESS_COLOR);
	else if (check == kPenSize)
		view->SetPenSize(8);
	else if (check == kFontSize)
		view->SetFontSize(18);
	else if (check == kOrigin)
		view->SetOrigin(4, 30);
	else if (check == kScale)
		view->SetScale(1.5);
	else if (check == kTranslate)
		view->TranslateBy(4, 30);
	else if (check == kRotate) {
		view->TranslateBy(60, 0);
		view->RotateBy(M_PI / 2);
	} else if (check == kNested) {
		begin_layer(view, opacity);
		mark(view, check, 0);
		view->SetHighColor(kBlue);
		mark(view, check, 4);
		if (opacity != 0)
			view->EndLayer();
	} else if (check == kPushed) {
		view->PushState();
		view->SetHighColor(kGreen);
		view->SetOrigin(4, 30);
		mark(view, check, 0);
		view->PopState();
	} else if (check == kPopInLayer)
		view->PopState();
	else {
		if (check == kPushInLayer) {
			view->ClipToRect(BRect(0, 0, 119, 18));
			view->PushState();
		}
		view->SetHighColor(kBlue);
	}
	mark(view, check, 2);

	if (opacity != 0)
		view->EndLayer();
	if (check == kOpacity)
		return;

	mark(view, check, 3);
	if (check == kPushed || check == kPushInLayer) {
		view->PopState();
		mark(view, check, 4);
	}
}


//!	Draws a check into a new bitmap.
static BBitmap*
draw_bitmap(int32 check, uint8 opacity)
{
	BBitmap* bitmap = new BBitmap(kBounds, B_RGBA32, true);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	memset(bitmap->Bits(), 255, bitmap->BitsLength());

	BView* view = new BView(kBounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap->AddChild(view);
	draw(view, check, opacity);
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


//!	Returns whether a check gives the same picture with and without a layer.
static bool
run_check(int32 check)
{
	sStep = kChecks[check];
	const int opacity = check == kOpacity ? 128 : 255;
	BBitmap* direct = draw_bitmap(check, 0);
	BBitmap* layered = draw_bitmap(check, opacity);

	for (int32 i = 0; i < direct->BitsLength(); i++) {
		const int expected = 255
			+ (((uint8*)direct->Bits())[i] - 255) * opacity / 255;
		const int value = ((uint8*)layered->Bits())[i];
		if (i % 4 != 3 && abs(value - expected) > kTolerance) {
			printf("%s: WRONG, %c at (%d, %d) is %d instead of %d\n", sStep,
				"BGR"[i % 4], (int)(i % direct->BytesPerRow() / 4),
				(int)(i / direct->BytesPerRow()), value, expected);
			return false;
		}
	}
	printf("%s: ok\n", sStep);
	delete direct;
	delete layered;
	return true;
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-LayerBeginStateTest", &status);
	if (status != B_OK)
		finish(kCannotRun, strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
			NULL)) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// The corner is only half red if the layer is really used.
	BBitmap* bitmap = draw_bitmap(kOpacity, 128);
	const int green = ((uint8*)bitmap->Bits())[1];
	if (green < 100 || green > 200)
		finish(kCannotRun, "layers don't work at all");

	sFailResult = kFailed;
	bool passed = true;
	for (int32 check = 0; check < kCheckCount; check++)
		passed &= run_check(check);

	finish(passed ? kPassed : kFailed, "all checks done");
	return kCannotRun;
}
