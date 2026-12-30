/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file pushed_states_test.cpp
	\brief Tests how the running app_server handles many pushed view states.

	A client that calls BView::PushState() without PopState() piles up states in
	app_server.

	- PushState() and PopState() must restore color, clipping, origin and scale.
	- Changing the origin of a view must not take longer the more states were
	  pushed.
	- Removing a view with very many pushed states must not crash app_server.
	- Neither must drawing with very many states that each have a clipping
	  region.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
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

// The longest step takes a second or so, some more on a Raspberry Pi; the rest
// is for a machine under load.
static const bigtime_t kStepTimeout = 20 * 1000000LL;

static const BRect kBounds(0, 0, 119, 119);
static const BRect kEverything(-200, -200, 200, 200);

// Would overflow the 256 KiB stack of a window thread if deleting each took
// only 7 bytes of it; an unfixed app_server uses about 64. A state has 336
// bytes in app_server, so this is about 14 MiB there, and about as much here.
static const int32 kStateCount = 40960;
// All states together move the drawing by this many pixels.
static const int32 kStateOffset = 80;

// The same with 44 bytes; an unfixed app_server uses about 112. Each new region
// is combined with all others, so more would take too long.
static const int32 kClippedStateCount = 6000;

static const int32 kOriginCount = 500;

static const uint32 kWhite = 0xffffff;
static const uint32 kRed = 0xff0000;
static const uint32 kGreen = 0x00ff00;
static const uint32 kBlue = 0x0000ff;

static team_id sServer = -1;
static const char* volatile sStep;
static volatile int sStepResult = kCannotRun;
static int64 sDeadline = B_INFINITE_TIMEOUT;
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


/*!	Starts a step that app_server has to complete within kStepTimeout.
	\param result The exit code if it does not, or if it crashes.
*/
static void
begin_step(const char* step, int result)
{
	atomic_set64(&sDeadline, B_INFINITE_TIMEOUT);
	sStep = step;
	sStepResult = result;
	atomic_set64(&sDeadline, system_time() + kStepTimeout);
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
		finish(sStepResult, "app_server is gone after: %s", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sStepResult, "app_server is in the debugger after: %s", sStep);
}


static status_t
watchdog(void*)
{
	while (true) {
		snooze(100000);
		check_server();
		if (system_time() > atomic_get64(&sDeadline)) {
			finish(sStepResult, "no answer from app_server within %d s: %s",
				(int)(kStepTimeout / 1000000), sStep);
		}
	}
	return B_OK;
}


/*!	A white bitmap to add views to, locked while it exists. */
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true)
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 0xff, fBitmap.BitsLength());
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BView* AddView()
	{
		BView* view = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
		view->SetViewColor(B_TRANSPARENT_COLOR);
		fBitmap.AddChild(view);
		return view;
	}

	/*!	Removes the view, and waits until app_server has deleted it. */
	void RemoveView(BView* view)
	{
		view->RemoveSelf();
		delete view;
		AddView()->Sync();
		check_server();
	}

	/*!	Waits for app_server, and returns the color of a pixel. */
	uint32 Pixel(BView* view, int32 x, int32 y) const
	{
		view->Sync();
		check_server();
		const uint8* row = (const uint8*)fBitmap.Bits()
			+ y * fBitmap.BytesPerRow();
		return ((const uint32*)row)[x] & 0xffffff;
	}

private:
	BBitmap	fBitmap;
};


// #pragma mark - restore


static bool
check_pixel(const char* what, const Canvas& canvas, BView* view, int32 x,
	int32 y, uint32 expected)
{
	const uint32 pixel = canvas.Pixel(view, x, y);
	if (pixel == expected)
		return true;

	printf("restore: %s: pixel (%d, %d) is %06x, expected %06x: WRONG\n", what,
		(int)x, (int)y, (unsigned)pixel, (unsigned)expected);
	fflush(stdout);
	return false;
}


/*!	Fills everything with nested states. The outer one is clipped to the pixels
	10 to 69, the inner one to 20 to 79 horizontally and 20 to 39 vertically.
*/
static bool
check_restore()
{
	begin_step("draw with nested states", kFailed);
	Canvas canvas;
	BView* view = canvas.AddView();
	BRegion outerClipping(BRect(0, 0, 29, 29));
	BRegion innerClipping(BRect(0, 0, 14, 4));

	view->SetHighColor(255, 0, 0);
	view->SetOrigin(10, 10);
	view->SetScale(2);
	view->ConstrainClippingRegion(&outerClipping);

	view->PushState();
	view->SetHighColor(0, 255, 0);
	view->SetOrigin(5, 5);
	view->SetScale(2);
	view->ConstrainClippingRegion(&innerClipping);

	// This one has no clipping of its own.
	view->PushState();
	view->SetHighColor(0, 0, 255);
	view->FillRect(kEverything);
	bool passed = check_pixel("inherited", canvas, view, 30, 30, kBlue);
	passed = check_pixel("inherited", canvas, view, 75, 30, kWhite) && passed;
	passed = check_pixel("inherited", canvas, view, 30, 60, kWhite) && passed;

	view->PopState();
	view->FillRect(kEverything);
	passed = check_pixel("inner", canvas, view, 30, 30, kGreen) && passed;
	passed = check_pixel("inner", canvas, view, 75, 30, kWhite) && passed;
	passed = check_pixel("inner", canvas, view, 30, 60, kWhite) && passed;

	// 40 to 47 with the origin and scale of the outer state
	view->PopState();
	view->FillRect(BRect(15, 15, 18, 18));
	passed = check_pixel("origin", canvas, view, 38, 44, kWhite) && passed;
	passed = check_pixel("origin", canvas, view, 44, 44, kRed) && passed;
	passed = check_pixel("origin", canvas, view, 50, 44, kWhite) && passed;

	view->FillRect(kEverything);
	passed = check_pixel("outer", canvas, view, 30, 30, kRed) && passed;
	passed = check_pixel("outer", canvas, view, 60, 60, kRed) && passed;
	passed = check_pixel("outer", canvas, view, 5, 5, kWhite) && passed;
	passed = check_pixel("outer", canvas, view, 75, 30, kWhite) && passed;

	if (passed)
		printf("restore: color, clipping, origin and scale: ok\n");
	fflush(stdout);
	return passed;
}


// #pragma mark - many states


/*!	Returns the shortest time of a few runs. */
static bigtime_t
measure_set_origin(BView* view)
{
	bigtime_t shortest = B_INFINITE_TIMEOUT;
	for (int32 run = 0; run < 3; run++) {
		view->Sync();
		const bigtime_t start = system_time();
		for (int32 i = 0; i < kOriginCount; i++)
			view->SetOrigin(1 + i % 2, 0);
		view->Sync();
		const bigtime_t time = system_time() - start;
		if (time < shortest)
			shortest = time;
	}
	view->SetOrigin(0, 0);
	check_server();
	return shortest;
}


static bool
check_many_states()
{
	begin_step("push many states", kFailed);
	Canvas canvas;
	BView* view = canvas.AddView();
	const bigtime_t before = measure_set_origin(view);

	// Each state adds to the transformation of the previous ones, which proves
	// below that they all exist.
	const BAffineTransform transform = BAffineTransform::AffineTranslation(
		(double)kStateOffset / kStateCount, 0);
	for (int32 i = 0; i < kStateCount; i++) {
		view->PushState();
		view->SetTransform(transform);
	}
	view->SetHighColor(0, 255, 0);
	view->FillRect(BRect(0, 0, 19, 19));
	if (canvas.Pixel(view, kStateOffset - 2, 10) != kWhite
		|| canvas.Pixel(view, kStateOffset + 1, 10) != kGreen) {
		finish(kCannotRun, "app_server did not keep all states");
	}

	begin_step("set the origin with many pushed states", kFailed);
	const bigtime_t after = measure_set_origin(view);

	// An unfixed app_server visits every state each time, which takes 20
	// million steps in all.
	const bigtime_t limit = 4 * before + 5000;
	const bool passed = after < limit;
	printf("time: setting the origin %d times took %lld us, with %d pushed "
		"states %lld us, limit %lld us: %s\n", (int)kOriginCount,
		(long long)before, (int)kStateCount, (long long)after,
		(long long)limit, passed ? "ok" : "SLOW");
	fflush(stdout);

	begin_step("remove a view with many pushed states", kFailed);
	canvas.RemoveView(view);
	printf("remove: a view with %d pushed states: ok\n", (int)kStateCount);
	fflush(stdout);
	return passed;
}


static bool
check_many_clippings()
{
	begin_step("push many states with clipping", kFailed);
	Canvas canvas;
	BView* view = canvas.AddView();

	// Only the first region is smaller than the view, so app_server has to
	// consider all of them.
	BRegion clipping(BRect(0, 0, 59, 119));
	view->ConstrainClippingRegion(&clipping);
	clipping.Set(kBounds);
	for (int32 i = 0; i < kClippedStateCount; i++) {
		if (i % 500 == 0) {
			view->Sync();
			begin_step("push many states with clipping", kFailed);
		}
		view->PushState();
		view->ConstrainClippingRegion(&clipping);
	}
	view->SetHighColor(0, 255, 0);
	view->FillRect(kBounds);
	const uint32 inside = canvas.Pixel(view, 30, 60);
	const uint32 outside = canvas.Pixel(view, 90, 60);
	const bool passed = inside == kGreen && outside == kWhite;
	printf("clipping: %d states: inside %06x (expected %06x), outside %06x "
		"(expected %06x): %s\n", (int)kClippedStateCount, (unsigned)inside,
		(unsigned)kGreen, (unsigned)outside, (unsigned)kWhite,
		passed ? "ok" : "WRONG");
	fflush(stdout);

	begin_step("remove a view with many clipped states", kFailed);
	canvas.RemoveView(view);
	return passed;
}


int
main()
{
	begin_step("connect", kCannotRun);
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-PushedStatesTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		// app_server makes the application the owner of the port for its
		// messages, so the port doesn't tell.
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	bool passed = check_restore();
	passed = check_many_states() && passed;
	passed = check_many_clippings() && passed;

	finish(passed ? kPassed : kFailed, "%s", passed
		? "app_server handles many pushed states correctly"
		: "see the checks above");
	return kCannotRun;
}
