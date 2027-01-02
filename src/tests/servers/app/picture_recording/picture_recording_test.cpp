/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_recording_test.cpp
	\brief Tests that a BPicture plays back what was drawn into it.

	Each check draws something into a view, then records the same calls into a
	BPicture and plays that. All pixels must be the same.

	The view is not in the corner of its bitmap, and most checks set an origin
	and a scale: a bad app_server converts some coordinates twice. It also
	misreads a recorded ConstrainClippingRegion(): it takes the left side of the
	region times 256 for the number of rects. With kClipLeft that is more than
	the message holds, and the call is ignored.

	All clipping regions are within the view. Everything is drawn into a bitmap,
	nothing appears on screen.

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
#include <Region.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

struct picture_check {
	const char*	name;
	void		(*draw)(BView* view);
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBitmapBounds(0, 0, 127, 95);
static const BRect kViewFrame(17, 11, 116, 80);
static const BRect kEverything(0, 0, 99, 69);
static const int32 kClipLeft = 8;
static const BPoint kNestedAt(5, 3);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;

static BPicture* sNestedPicture = NULL;
	// only set while recording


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


static void
set_origin_and_scale(BView* view)
{
	view->SetOrigin(6, 5);
	view->SetScale(1.5);
}


static void
draw_at_locations(BView* view)
{
	const BPoint locations[2] = { BPoint(4, 14), BPoint(18, 18) };
	view->DrawString("Ag", locations, 2);
}


static void
fill_shape(BView* view, const BGradient* gradient = NULL)
{
	BShape shape;
	shape.MoveTo(BPoint(0, 0));
	shape.LineTo(BPoint(16, 0));
	shape.LineTo(BPoint(16, 12));
	shape.Close();
	if (gradient != NULL)
		view->FillShape(&shape, *gradient);
	else
		view->FillShape(&shape);
}


static void
clip(BView* view)
{
	BRegion region(BRect(kClipLeft, 4, 27, 19));
	region.Include(BRect(36, 10, 51, 29));
	view->ConstrainClippingRegion(&region);
}


static void
draw_clipped_unscaled(BView* view)
{
	clip(view);
	view->FillRect(kEverything);
}


static void
draw_plain(BView* view)
{
	set_origin_and_scale(view);
	view->FillRect(BRect(30, 20, 40, 30));
	view->DrawString("Ag", BPoint(4, 14));
}


static void
draw_shape_after_string(BView* view)
{
	set_origin_and_scale(view);
	view->DrawString("A", BPoint(4, 14));
	fill_shape(view);
}


static void
draw_shape_after_locations(BView* view)
{
	set_origin_and_scale(view);
	draw_at_locations(view);
	fill_shape(view);
}


static void
draw_gradient_shape(BView* view)
{
	set_origin_and_scale(view);
	// One color only: this is about the place of the shape, not of the colors.
	BGradientLinear gradient(BPoint(20, 0), BPoint(36, 0));
	gradient.AddColor(make_color(0, 0, 255), 0);
	gradient.AddColor(make_color(0, 0, 255), 255);
	view->MovePenTo(20, 12);
	fill_shape(view, &gradient);
}


static void
draw_clipped(BView* view)
{
	set_origin_and_scale(view);
	clip(view);
	view->FillRect(kEverything);
}


static void
draw_clipped_then_moved(BView* view)
{
	clip(view);
	set_origin_and_scale(view);
	view->FillRect(kEverything);
}


static void
draw_nothing_clipped(BView* view)
{
	view->FillRect(BRect(10, 10, 19, 19));
	BRegion empty;
	view->ConstrainClippingRegion(&empty);
	view->FillRect(kEverything);
}


static void
draw_clipping_removed(BView* view)
{
	draw_clipped_unscaled(view);
	view->ConstrainClippingRegion(NULL);
	view->FillRect(BRect(60, 40, 79, 59));
}


static void
draw_clipping_popped(BView* view)
{
	view->PushState();
	draw_clipped_unscaled(view);
	view->PopState();
	view->FillRect(BRect(60, 40, 79, 59));
}


static void
draw_nested(BView* view)
{
	if (sNestedPicture != NULL)
		view->DrawPictureAsync(sNestedPicture, kNestedAt);
	else {
		view->PushState();
		view->SetOrigin(kNestedAt);
		draw_clipped_unscaled(view);
		view->PopState();
	}
	view->FillRect(BRect(70, 45, 79, 59));
}


static const picture_check kChecks[] = {
	{ "rect and string", draw_plain },
	{ "string with locations", draw_at_locations },
	{ "shape after a string", draw_shape_after_string },
	{ "string with locations and shape, scaled", draw_shape_after_locations },
	{ "shape with a gradient", draw_gradient_shape },
	{ "clipping region", draw_clipped },
	{ "origin and scale after the clipping region", draw_clipped_then_moved },
	{ "empty clipping region", draw_nothing_clipped },
	{ "clipping region removed", draw_clipping_removed },
	{ "clipping region of a popped state", draw_clipping_popped },
	{ "clipping region of a nested picture", draw_nested }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);


// #pragma mark -


static BPicture*
record(BView* view, void (*draw)(BView* view))
{
	view->BeginPicture(new BPicture);
	view->PushState();
	draw(view);
	view->PopState();
	BPicture* picture = view->EndPicture();
	if (picture == NULL) {
		check_server();
		finish(kCannotRun, "%s: cannot record the picture", sStep);
	}
	return picture;
}


//!	Returns if playing the recorded calls draws the same as the calls.
static bool
run_check(BBitmap& bitmap, BView* view, const picture_check& check)
{
	sStep = check.name;
	const int32 length = bitmap.BitsLength();
	const uint8* bits = (const uint8*)bitmap.Bits();

	memset(bitmap.Bits(), 0xff, length);
	view->PushState();
	check.draw(view);
	view->PopState();
	view->Sync();
	check_server();

	uint8* expected = (uint8*)malloc(length);
	if (expected == NULL)
		finish(kCannotRun, "out of memory");
	memcpy(expected, bits, length);

	if (check.draw == draw_nested)
		sNestedPicture = record(view, draw_clipped_unscaled);
	BPicture* picture = record(view, check.draw);

	memset(bitmap.Bits(), 0xff, length);
	view->DrawPicture(picture, B_ORIGIN);
	check_server();

	bool drawn = false;
	int32 wrong = 0;
	int32 first = 0;
	for (int32 i = 0; i < length; i++) {
		if (i % 4 == 3)
			continue;
		if (expected[i] != 0xff)
			drawn = true;
		if (expected[i] != bits[i] && wrong++ == 0)
			first = i;
	}
	if (!drawn)
		finish(kCannotRun, "%s: nothing was drawn without a picture", sStep);

	if (wrong == 0)
		printf("%s: ok\n", sStep);
	else {
		const int32 bytesPerRow = bitmap.BytesPerRow();
		printf("%s: wrong, first at (%d, %d): %d instead of %d\n", sStep,
			(int)(first % bytesPerRow / 4), (int)(first / bytesPerRow),
			bits[first], expected[first]);
	}
	fflush(stdout);

	free(expected);
	delete picture;
	delete sNestedPicture;
	sNestedPicture = NULL;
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
	BApplication app("application/x-vnd.Renku-PictureRecordingTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	BBitmap bitmap(kBitmapBounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(kViewFrame, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	bitmap.AddChild(view);
	view->SetHighColor(0, 0, 0);
	view->SetLowColor(255, 255, 255);
	view->Sync();

	// This works in any case.
	if (!run_check(bitmap, view, kChecks[0]))
		finish(kCannotRun, "pictures don't work at all");

	sFailResult = kFailed;
	int failed = 0;
	for (int32 i = 1; i < kCheckCount; i++) {
		if (!run_check(bitmap, view, kChecks[i]))
			failed++;
	}
	bitmap.Unlock();

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)kCheckCount - 1);
	return kCannotRun;
}
