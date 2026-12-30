/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file clip_picture_bounds_test.cpp
	\brief Tests that a clip picture is only drawn within its mask.

	app_server draws the picture passed to ClipToPicture() into a mask bitmap.
	If the picture is larger than the view, that bitmap is cut to the view. A
	bad app_server forgets about this as soon as the picture sets a clipping of
	its own, and draws outside of the bitmap.

	The pictures here only reach out of the bitmap to the left or right, and
	never in its first or last row. What a bad app_server draws there ends up in
	the row above or below, at the other side of the same bitmap: it shows as
	wrong pixels, and no other memory is written to.

	Pictures record ClipToRect() and ClipToInverseRect() here, since app_server
	misreads a recorded ConstrainClippingRegion().

	Everything is drawn into a bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

/*!	A clip picture: \a dot and \a fill are filled, after clipping to \a clip and
	to the inverse of \a hole, if these are valid.
*/
struct picture_check {
	const char*	name;
	BRect		dot;
	BRect		fill;
	BRect		clip;
	BRect		hole;
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBounds(0, 0, 63, 47);
static const BRect kNone;

// The dot at the other side makes the first three pictures wider than the view,
// and app_server cuts their mask to (0, 0)-(63, 31). It must not be smaller:
// keep the rows of the fill within 1 to 30.
static const picture_check kChecks[] = {
	{ "no clipping, too wide", BRect(0, 0, 1, 1), BRect(40, 4, 79, 29),
		kNone, kNone },
	{ "ClipToRect() past the right side", BRect(0, 0, 1, 1),
		BRect(40, 4, 79, 29), BRect(0, 0, 79, 20), kNone },
	{ "ClipToInverseRect(), past the left side", BRect(62, 0, 63, 1),
		BRect(-16, 4, 23, 29), kNone, BRect(4, 8, 11, 15) },
	// This mask is not cut, and starts at (20, 12).
	{ "both, within the view", BRect(20, 12, 21, 13), BRect(20, 12, 43, 35),
		BRect(16, 16, 51, 31), BRect(28, 20, 35, 27) }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);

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


static bool
is_drawn(const picture_check& check, BPoint point)
{
	if (check.clip.IsValid() && !check.clip.Contains(point))
		return false;
	if (check.hole.IsValid() && check.hole.Contains(point))
		return false;
	return check.dot.Contains(point) || check.fill.Contains(point);
}


//!	Fills the view through the clip picture, and returns if that went well.
static bool
run_check(BBitmap& bitmap, BView* view, const picture_check& check)
{
	sStep = check.name;

	BPicture recording;
	view->BeginPicture(&recording);
	if (check.clip.IsValid())
		view->ClipToRect(check.clip);
	if (check.hole.IsValid())
		view->ClipToInverseRect(check.hole);
	view->FillRect(check.dot);
	view->FillRect(check.fill);
	BPicture* picture = view->EndPicture();
	if (picture == NULL) {
		check_server();
		finish(kCannotRun, "%s: cannot record the picture", sStep);
	}

	memset(bitmap.Bits(), 0xff, bitmap.BitsLength());
	view->PushState();
	view->ClipToPicture(picture);
	view->FillRect(kBounds);
	view->PopState();
	view->Sync();
	check_server();

	int32 wrong = 0;
	BRect frame;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		const uint8* row = (const uint8*)bitmap.Bits()
			+ y * bitmap.BytesPerRow();
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const BPoint point(x, y);
			const uint8 green = row[x * 4 + 1];
			if (is_drawn(check, point) ? green < 8 : green > 247)
				continue;

			const BRect pixel(point, point);
			frame = wrong++ == 0 ? pixel : frame | pixel;
		}
	}

	if (wrong == 0)
		printf("%s: ok\n", sStep);
	else {
		printf("%s: %d wrong pixels in (%d, %d)-(%d, %d)\n", sStep, (int)wrong,
			(int)frame.left, (int)frame.top, (int)frame.right,
			(int)frame.bottom);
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
	BApplication app("application/x-vnd.Renku-ClipPictureBoundsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	BBitmap bitmap(kBounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(kBounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);
	view->SetHighColor(0, 0, 0);
	view->Sync();

	// The first picture has no clipping of its own, that works in any case.
	if (!run_check(bitmap, view, kChecks[0]))
		finish(kCannotRun, "clipping to a picture doesn't work at all");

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
