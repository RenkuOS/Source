/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_pattern_font_test.cpp
	\brief Tests the pattern and the font size when recording a BPicture.

	Each check draws the same in two ways, usually directly and with a picture.
	All pixels must be the same.

	- The pattern checks test libbe, which only sends a pattern that app_server
	  doesn't have yet. They need the libbe to test in this process.
	- The font checks test app_server: the font size must be scaled once, no
	  matter if the scale is set in the picture or in the view that plays it.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

typedef void (*draw_function)(BView* view);

struct picture_check {
	const char*		name;
	draw_function	expected;
	draw_function	tested;
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBounds(0, 0, 127, 63);
static const BRect kLeft(4, 4, 23, 43);
static const BRect kMiddle(44, 4, 63, 43);
static const BRect kRight(84, 4, 103, 43);
static const float kScale = 2;
static const float kFontSize = 9;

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


static BPicture*
end_picture(BView* view)
{
	BPicture* picture = view->EndPicture();
	if (picture == NULL) {
		check_server();
		finish(kCannotRun, "%s: cannot record a picture", sStep);
	}
	return picture;
}


static void
play(BView* view, BPicture* picture)
{
	view->DrawPicture(picture, B_ORIGIN);
	delete picture;
}


// #pragma mark - pattern


static void
fill_right_low(BView* view)
{
	view->FillRect(kLeft);
	view->FillRect(kRight, B_SOLID_LOW);
}


static void
fill_left_low(BView* view)
{
	view->FillRect(kLeft, B_SOLID_LOW);
	view->FillRect(kRight);
}


static void
fill_after_picture(BView* view)
{
	view->FillRect(kLeft, B_SOLID_LOW);
	view->BeginPicture(new BPicture);
	view->FillRect(kMiddle);
	delete end_picture(view);
	view->FillRect(kRight);
}


static void
fill_same_in_picture(BView* view)
{
	view->FillRect(kLeft, B_SOLID_LOW);
	view->BeginPicture(new BPicture);
	view->FillRect(kRight, B_SOLID_LOW);
	BPicture* picture = end_picture(view);
	view->FillRect(kLeft);
	play(view, picture);
}


static void
fill_after_nested_picture(BView* view)
{
	view->BeginPicture(new BPicture);
	view->FillRect(kLeft);
	view->BeginPicture(new BPicture);
	view->FillRect(kMiddle, B_SOLID_LOW);
	delete end_picture(view);
	view->FillRect(kRight, B_SOLID_LOW);
	play(view, end_picture(view));
}


static void
fill_in_appended_picture(BView* view)
{
	view->BeginPicture(new BPicture);
	view->FillRect(kLeft);
	BPicture* picture = end_picture(view);
	view->FillRect(kLeft, B_SOLID_LOW);
	view->AppendToPicture(picture);
	view->FillRect(kRight, B_SOLID_LOW);
	play(view, end_picture(view));
}


static const picture_check kPatternChecks[] = {
	{ "pattern after a picture", fill_left_low, fill_after_picture },
	{ "same pattern in a picture", fill_right_low, fill_same_in_picture },
	{ "pattern after a nested picture", fill_right_low,
		fill_after_nested_picture },
	{ "same pattern in an appended picture", fill_right_low,
		fill_in_appended_picture }
};


// #pragma mark - font size


static void
draw_text(BView* view)
{
	view->DrawString("Ag", BPoint(4, 22));
}


static void
draw_scaled(BView* view)
{
	view->SetScale(kScale);
	view->SetFontSize(kFontSize);
	draw_text(view);
}


static void
play_in_scaled_view(BView* view)
{
	view->BeginPicture(new BPicture);
	view->SetFontSize(kFontSize);
	draw_text(view);
	BPicture* picture = end_picture(view);
	view->SetScale(kScale);
	play(view, picture);
}


static BPicture*
record_size_before_scale(BView* view)
{
	view->BeginPicture(new BPicture);
	view->SetFontSize(kFontSize);
	view->SetScale(kScale);
	draw_text(view);
	BPicture* picture = end_picture(view);
	view->SetScale(1);
	return picture;
}


static BPicture*
record_size_after_scale(BView* view)
{
	view->BeginPicture(new BPicture);
	draw_scaled(view);
	BPicture* picture = end_picture(view);
	view->SetScale(1);
	return picture;
}


static void
play_size_after_scale(BView* view)
{
	play(view, record_size_after_scale(view));
}


/*!	The scale gets into the picture when the recording starts. The pushed state
	has a scale of 1, but gets the one of the state below.
*/
static void
play_font_in_pushed_state(BView* view)
{
	view->SetScale(kScale);
	view->BeginPicture(new BPicture);
	view->PushState();
	BFont font(be_plain_font);
	font.SetSize(kFontSize);
	view->SetFont(&font);
	draw_text(view);
	view->PopState();
	BPicture* picture = end_picture(view);
	view->SetScale(1);
	play(view, picture);
}


static void
play_nested_picture(BView* view)
{
	view->BeginPicture(new BPicture);
	view->SetScale(kScale);
	view->BeginPicture(new BPicture);
	view->SetFontSize(kFontSize);
	draw_text(view);
	BPicture* nested = end_picture(view);
	view->SetScale(1);
	view->DrawPictureAsync(nested, B_ORIGIN);
	BPicture* picture = end_picture(view);
	play(view, picture);
	delete nested;
}


static void
fill_clipped(BView* view, BPicture* clipping)
{
	view->ClipToPicture(clipping);
	view->FillRect(kBounds);
	view->Sync();
	delete clipping;
}


static void
clip_size_before_scale(BView* view)
{
	fill_clipped(view, record_size_before_scale(view));
}


static void
clip_size_after_scale(BView* view)
{
	fill_clipped(view, record_size_after_scale(view));
}


static void
draw_layer(BView* view, bool sizeInLayer)
{
	view->SetScale(kScale);
	if (!sizeInLayer)
		view->SetFontSize(kFontSize);
	view->BeginLayer(255);
	if (sizeInLayer)
		view->SetFontSize(kFontSize);
	draw_text(view);
	view->EndLayer();
	// The layer leaves its font behind.
	view->DrawString("x", BPoint(40, 22));
}


static void
draw_size_before_layer(BView* view)
{
	draw_layer(view, false);
}


static void
draw_size_in_layer(BView* view)
{
	draw_layer(view, true);
}


static const picture_check kFontChecks[] = {
	{ "picture in a scaled view", draw_scaled, play_in_scaled_view },
	{ "font size after the scale", draw_scaled, play_size_after_scale },
	{ "font in a pushed state, recorded in a scaled view", draw_scaled,
		play_font_in_pushed_state },
	{ "font size in a nested picture", draw_scaled, play_nested_picture },
	{ "font size in a clipping picture", clip_size_before_scale,
		clip_size_after_scale },
	{ "font size in a layer", draw_size_before_layer, draw_size_in_layer }
};


// #pragma mark -


//!	A bitmap with what \a draw draws.
class Canvas {
public:
	Canvas(draw_function draw)
		:
		fBitmap(kBounds, B_RGB32, true)
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		BView* view = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
		view->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(view);
		view->SetHighColor(0, 0, 0);
		view->SetLowColor(255, 0, 0);
		view->Sync();
		memset(fBitmap.Bits(), 0xff, fBitmap.BitsLength());

		draw(view);
		view->Sync();
		check_server();
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	uint32 Pixel(int32 x, int32 y) const
	{
		return ((const uint32*)((const uint8*)fBitmap.Bits()
			+ y * fBitmap.BytesPerRow()))[x] & 0xffffff;
	}

private:
	BBitmap	fBitmap;
};


static bool
run_check(const picture_check& check)
{
	sStep = check.name;
	Canvas expected(check.expected);
	Canvas tested(check.tested);

	bool drawn = false;
	int wrong = 0;
	int firstX = 0;
	int firstY = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			drawn |= expected.Pixel(x, y) != 0xffffff;
			if (tested.Pixel(x, y) != expected.Pixel(x, y) && wrong++ == 0) {
				firstX = x;
				firstY = y;
			}
		}
	}
	if (!drawn)
		finish(kCannotRun, "%s: nothing was drawn to compare with", sStep);

	if (wrong == 0)
		printf("%s: ok\n", sStep);
	else {
		printf("%s: WRONG, %d pixels, the first at %d, %d is %06x instead of "
			"%06x\n", sStep, wrong, firstX, firstY,
			(unsigned)tested.Pixel(firstX, firstY),
			(unsigned)expected.Pixel(firstX, firstY));
	}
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
	BApplication app("application/x-vnd.Renku-PicturePatternFontTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	// This works in any case.
	if (!run_check(kFontChecks[0]))
		finish(kCannotRun, "pictures don't work at all");

	sFailResult = kFailed;
	const int patternCount = sizeof(kPatternChecks) / sizeof(kPatternChecks[0]);
	int patternFailed = 0;
	for (int i = 0; i < patternCount; i++) {
		if (!run_check(kPatternChecks[i]))
			patternFailed++;
	}

	const int fontCount = sizeof(kFontChecks) / sizeof(kFontChecks[0]);
	int fontFailed = 0;
	for (int i = 1; i < fontCount; i++) {
		if (!run_check(kFontChecks[i]))
			fontFailed++;
	}

	finish(patternFailed + fontFailed == 0 ? kPassed : kFailed,
		"%d of %d pattern checks (libbe) and %d of %d font checks (app_server) "
		"failed", patternFailed, patternCount, fontFailed, fontCount - 1);
	return kCannotRun;
}
