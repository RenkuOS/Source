/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file hidden_layers_test.cpp
	\brief Tests how the running app_server ends layers it can't draw.

	- A layer that is ended while its view is hidden must not be drawn, but the
	  view must draw normally once it is shown again. If the layer stays open,
	  it records all further drawing, and the view remains blank.
	- The memory of app_server must not grow by the contents of layers that were
	  ended in a hidden view, or that were still open when their view was
	  removed.
	- Removing a view with very many open layers must not crash app_server.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// One step takes milliseconds, or a second or so for the open layers, also on
// a Raspberry Pi; the rest is for a machine under load.
static const bigtime_t kStepTimeout = 20 * 1000000LL;
static const bigtime_t kLeakTimeout = 30 * 1000000LL;

// The bitmap has 57600 bytes. An unfixed app_server loses two of them each
// time, about 90 MiB in all.
static const BRect kBounds(0, 0, 119, 119);
static const int32 kWarmUpCount = 50;
static const int32 kLeakCount = 400;

// Would overflow the 256 KiB stack of a window thread if each took a call.
static const int32 kOpenLayerCount = 10000;

static const uint32 kWhite = 0xffffff;
static const uint32 kRed = 0xff0000;
static const uint32 kGreen = 0x00ff00;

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


static int64
server_memory()
{
	int64 total = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(sServer, &cookie, &info) == B_OK)
		total += info.ram_size;
	if (total == 0)
		finish(kCannotRun, "cannot read the memory use of app_server");
	return total;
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

	/*!	Waits for app_server, and returns the color in the center. */
	uint32 Pixel(BView* view) const
	{
		view->Sync();
		check_server();
		const uint8* row = (const uint8*)fBitmap.Bits()
			+ 60 * fBitmap.BytesPerRow();
		return ((const uint32*)row)[60] & 0xffffff;
	}

private:
	BBitmap	fBitmap;
};


// #pragma mark - drawing


/*!	Ignores differences by the rounding of blended colors. */
static bool
is_color(uint32 pixel, uint32 color)
{
	return ((pixel ^ color) & 0xf0f0f0) == 0;
}


static bool
check_drawing(const char* what, bool hideBeforeBegin, bool showBeforeEnd,
	bool nested)
{
	begin_step("draw in a hidden view", kCannotRun);
	Canvas canvas;
	BView* view = canvas.AddView();
	view->Hide();
	view->FillRect(kBounds);
	if (canvas.Pixel(view) != kWhite)
		finish(kCannotRun, "a hidden view is drawn");
	view->Show();
	view->SetHighColor(255, 255, 255);
	view->SetLowColor(255, 0, 0);

	begin_step(what, kFailed);
	if (hideBeforeBegin)
		view->Hide();
	view->BeginLayer(255);
	if (nested)
		view->BeginLayer(255);

	// libbe sends the pattern only here, not again below. So this also tests
	// that a hidden layer still changes the state of its view.
	view->FillRect(kBounds, B_SOLID_LOW);

	if (!hideBeforeBegin)
		view->Hide();
	if (showBeforeEnd)
		view->Show();
	if (nested)
		view->EndLayer();
	view->EndLayer();
	const uint32 layer = canvas.Pixel(view);
	const uint32 expectedLayer = showBeforeEnd ? kRed : kWhite;

	if (!showBeforeEnd)
		view->Show();
	view->SetLowColor(0, 255, 0);
	view->FillRect(kBounds, B_SOLID_LOW);
	const uint32 after = canvas.Pixel(view);

	const bool passed = is_color(layer, expectedLayer)
		&& is_color(after, kGreen);
	printf("draw: %s: after the layer %06x (expected %06x), after drawing in "
		"the shown view %06x (expected %06x): %s\n", what, (unsigned)layer,
		(unsigned)expectedLayer, (unsigned)after, (unsigned)kGreen,
		passed ? "ok" : "WRONG");
	fflush(stdout);
	return passed;
}


// #pragma mark - leak


/*!	Draws a bitmap into each of two nested layers, and removes the view. */
static void
use_layers(const BBitmap& bitmap, bool end, int32 count, bigtime_t timeout)
{
	Canvas canvas;
	for (int32 i = 0; i < count; i++) {
		begin_step("remove a view that used layers", kFailed);
		BView* view = canvas.AddView();
		if (end)
			view->Hide();
		view->BeginLayer(255);
		view->DrawBitmapAsync(&bitmap, B_ORIGIN);
		view->BeginLayer(255);
		view->DrawBitmapAsync(&bitmap, B_ORIGIN);
		if (end) {
			view->EndLayer();
			view->EndLayer();
		}
		if (canvas.Pixel(view) != kWhite)
			finish(kCannotRun, "the layers were not recorded");
		view->RemoveSelf();
		delete view;

		if (system_time() > timeout)
			finish(kCannotRun, "too slow, only %d views", (int)i);
	}
	// The last view is gone when this one is known.
	canvas.Pixel(canvas.AddView());
}


static bool
check_leak(const char* what, bool end, bigtime_t timeout)
{
	BBitmap bitmap(kBounds, B_RGB32);
	if (bitmap.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	memset(bitmap.Bits(), 0x55, bitmap.BitsLength());

	// The first ones fill the caches of the allocator.
	use_layers(bitmap, end, kWarmUpCount, timeout);
	const int64 before = server_memory();
	use_layers(bitmap, end, kLeakCount, timeout);
	const int64 growth = server_memory() - before;

	// It grows by all of the layers or, apart from noise, not at all. Losing
	// only one of the two must fail, too.
	const int64 limit = (int64)bitmap.BitsLength() * kLeakCount / 2;
	const bool passed = growth < limit;
	printf("leak: %d views with two layers %s, app_server grew by %lld KiB, "
		"limit %lld KiB: %s\n", (int)kLeakCount, what,
		(long long)growth / 1024, (long long)limit / 1024,
		passed ? "ok" : "LEAK");
	fflush(stdout);
	return passed;
}


static void
check_open_layers()
{
	begin_step("remove a view with many open layers", kFailed);
	Canvas canvas;
	BView* view = canvas.AddView();
	for (int32 i = 0; i < kOpenLayerCount; i++)
		view->BeginLayer(255);
	view->RemoveSelf();
	delete view;
	canvas.Pixel(canvas.AddView());
	printf("open: removed a view with %d open layers: ok\n",
		(int)kOpenLayerCount);
	fflush(stdout);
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
	BApplication app("application/x-vnd.Renku-HiddenLayersTest", &status);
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

	bool passed = check_drawing("begun hidden, ended visible", true, true,
		false);
	passed = check_drawing("begun and ended hidden", true, false, false)
		&& passed;
	passed = check_drawing("begun visible, ended hidden", false, false, false)
		&& passed;
	passed = check_drawing("nested, begun and ended hidden", true, false, true)
		&& passed;

	const bigtime_t timeout = system_time() + kLeakTimeout;
	passed = check_leak("ended while hidden", true, timeout) && passed;
	passed = check_leak("never ended", false, timeout) && passed;

	check_open_layers();

	finish(passed ? kPassed : kFailed, "%s", passed
		? "app_server ends hidden and unfinished layers correctly"
		: "see the checks above");
	return kCannotRun;
}
