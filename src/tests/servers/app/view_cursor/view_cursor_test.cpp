/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file view_cursor_test.cpp
	\brief Tests that BView::SetViewCursor() doesn't wait, and isn't lost.

	- Setting the cursor of a view must not wait for app_server each time. Every
	  answer of app_server is a message that the kernel counts on the port it
	  is read from.
	- A cursor set right after AddChild() must be used, even if app_server is
	  still busy with what the window has drawn before.
	- A BCursor may be deleted right after it was set.

	Nothing can read back the cursor of a view, only the one that is shown. So
	a small window opens below the mouse pointer, wherever that is. Hiding and
	showing the window makes app_server look up the cursor of the view below the
	pointer, without the mouse being moved.

	This tests libbe, not app_server.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Cursor.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// The test takes a second or two. The rest is for a slow machine under load.
static const bigtime_t kTimeout = 40 * 1000000LL;
static const bigtime_t kDrawTimeout = 10 * 1000000LL;

static const int32 kCalls = 200;
static const int32 kRounds = 3;
static const int32 kCursorSize = 8;

// app_server lets others in after 10 ms of drawing, so this is long enough for
// the cursor to overtake what comes after the drawing.
static const bigtime_t kBusyTime = 60000;
static const int32 kMaxEllipses = 25600;

static team_id sServer = -1;
static int32 sFinished;
static int sFailures;


//!	Only counts how often it is drawn.
class Canvas : public BView {
public:
	Canvas(BRect frame)
		:
		BView(frame, "canvas", B_FOLLOW_NONE, B_WILL_DRAW),
		fDrawn(0)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		atomic_add(&fDrawn, 1);
	}

	int32 Drawn()
	{
		return atomic_get(&fDrawn);
	}

private:
	int32	fDrawn;
};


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
	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(kFailed, "app_server is gone");
	if (info.debugger_nub_thread >= 0)
		finish(kFailed, "app_server is in the debugger");
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		check_server();
	}
	finish(kFailed, "not done after %d s", (int)(kTimeout / 1000000));
	return B_OK;
}


static void
report(const char* name, bool ok)
{
	if (!ok)
		sFailures++;
	printf("%s: %s\n", name, ok ? "ok" : "WRONG");
	fflush(stdout);
}


/*!	Returns how many answers of app_server this team has read so far, through
	the application's link and through those of its windows.
*/
static int32
count_replies()
{
	port_id appPort;
	{
		BPrivate::AppServerLink link;
		appPort = link.ReceiverPort();
	}

	int32 count = 0;
	bool found = false;
	int32 cookie = 0;
	port_info info;
	while (get_next_port_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.port == appPort)
			found = true;
		else if (strcmp(info.name, "w<app_server") != 0)
			continue;
		count += info.total_count;
	}
	if (!found)
		finish(kCannotRun, "cannot find the port of the application's link");
	return count;
}


static rgb_color
next_color()
{
	static uint8 sCount = 0;
	sCount++;
	rgb_color color = { (uint8)(sCount * 8), 128, (uint8)(255 - sCount * 8),
		255 };
	return color;
}


static BCursor*
create_cursor(rgb_color color)
{
	BBitmap bitmap(BRect(0, 0, kCursorSize - 1, kCursorSize - 1), B_RGBA32);
	if (bitmap.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	uint8* bits = (uint8*)bitmap.Bits();
	for (int32 i = 0; i < bitmap.BitsLength(); i += 4) {
		bits[i] = color.blue;
		bits[i + 1] = color.green;
		bits[i + 2] = color.red;
		bits[i + 3] = 255;
	}

	BCursor* cursor = new BCursor(&bitmap, BPoint(0, 0));
	if (cursor->InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a cursor");
	return cursor;
}


/*!	Lets app_server look up the cursor of the view below the pointer.
	\return whether that is the one with the given \a color.
*/
static bool
shows_cursor(Canvas* canvas, rgb_color color)
{
	// This waits until the cursor was set, as it uses the same link.
	BPoint hotSpot;
	get_mouse_bitmap(NULL, &hotSpot);

	BWindow* window = canvas->Window();
	const int32 drawn = canvas->Drawn();
	window->Hide();
	window->Show();
	window->Sync();

	BBitmap* bitmap = NULL;
	const status_t status = get_mouse_bitmap(&bitmap, &hotSpot);

	// app_server ignores what is drawn until the window has been updated.
	window->Unlock();
	const bigtime_t end = system_time() + kDrawTimeout;
	while (canvas->Drawn() == drawn) {
		if (system_time() > end)
			finish(kCannotRun, "the window is not drawn, is it covered?");
		snooze(1000);
	}
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");

	if (status != B_OK || bitmap == NULL)
		return false;

	const uint8* bits = (const uint8*)bitmap->Bits();
	const bool matches
		= bitmap->Bounds() == BRect(0, 0, kCursorSize - 1, kCursorSize - 1)
			&& bits[0] == color.blue && bits[1] == color.green
			&& bits[2] == color.red;
	delete bitmap;
	return matches;
}


/*!	Whether the cursor of \a view, which app_server must already have, can be
	seen: it can't if the pointer has left our window.
*/
static bool
is_below_pointer(Canvas* canvas, BView* view)
{
	canvas->Sync();
	const rgb_color color = next_color();
	BCursor* cursor = create_cursor(color);
	view->SetViewCursor(cursor);
	delete cursor;
	return shows_cursor(canvas, color);
}


//!	Sends drawing commands without waiting for them.
static void
keep_busy(Canvas* canvas, int32 ellipses)
{
	BWindow* window = canvas->Window();
	window->BeginViewTransaction();
	for (int32 i = 0; i < ellipses; i++)
		canvas->FillEllipse(canvas->Bounds());
	window->EndViewTransaction();
}


//!	Returns how many ellipses keep app_server busy for \c kBusyTime.
static int32
calibrate(Canvas* canvas)
{
	for (int32 count = 100; count <= kMaxEllipses; count *= 2) {
		canvas->Sync();
		const bigtime_t start = system_time();
		keep_busy(canvas, count);
		const bigtime_t sent = system_time();
		canvas->Sync();
		// Only what is left after sending keeps app_server busy.
		if (system_time() - sent >= kBusyTime) {
			printf("busy: %d ellipses, %.1f ms\n", (int)count,
				(system_time() - start) / 1000.0);
			return count;
		}
	}
	finish(kCannotRun, "cannot keep app_server busy");
	return 0;
}


static void
check_waits(BView* view)
{
	view->Window()->Sync();
	view->SetViewCursor(B_CURSOR_SYSTEM_DEFAULT);

	const int32 before = count_replies();
	const bigtime_t start = system_time();
	for (int32 i = 0; i < kCalls; i++) {
		view->SetViewCursor((i & 1) != 0
			? B_CURSOR_SYSTEM_DEFAULT : B_CURSOR_I_BEAM);
	}
	const bigtime_t time = system_time() - start;
	const int32 replies = count_replies() - before;

	printf("answers for %d calls: %d\n", (int)kCalls, (int)replies);
	printf("time per call: %.1f us\n", (double)time / kCalls);
	report("setting a cursor doesn't wait", replies <= kCalls / 10);
}


/*!	Sets a cursor while app_server is busy with the window, for a view that was
	just added if \a add is \c true, or else for one that is already there.
*/
static void
check_cursor(Canvas* canvas, bool add, int32 ellipses, const char* name)
{
	bool ok = true;
	for (int32 i = 0; ok && i < kRounds; i++) {
		// Smaller, so that app_server still has to draw the canvas around it.
		BView* view = new BView(canvas->Bounds().InsetByCopy(32, 32), "view",
			B_FOLLOW_NONE, 0);
		if (!add) {
			canvas->AddChild(view);
			canvas->Sync();
		}

		// created before, as that waits for app_server
		const rgb_color color = next_color();
		BCursor* cursor = create_cursor(color);

		keep_busy(canvas, ellipses);
		const bigtime_t sent = system_time();
		if (add)
			canvas->AddChild(view);
		view->SetViewCursor(cursor);
		delete cursor;

		canvas->Sync();
		if (system_time() - sent < kBusyTime / 3)
			finish(kCannotRun, "app_server was not busy");

		ok = shows_cursor(canvas, color);
		if (!ok && !is_below_pointer(canvas, view))
			finish(kCannotRun, "the window is no longer below the pointer");

		view->RemoveSelf();
		delete view;
	}
	report(name, ok);
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ViewCursorTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	BPoint where;
	uint32 buttons;
	if (get_mouse(&where, &buttons) != B_OK)
		finish(kCannotRun, "cannot get the position of the pointer");

	BWindow* window = new BWindow(BRect(where.x - 64, where.y - 64,
			where.x + 64, where.y + 64), "view cursor",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS);
	Canvas* canvas = new Canvas(window->Bounds());
	window->AddChild(canvas);
	window->Show();

	// The lock is kept, so that the window's thread asks app_server nothing.
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	if (!is_below_pointer(canvas, canvas))
		finish(kCannotRun, "cannot show a window below the pointer");
	const int32 ellipses = calibrate(canvas);

	check_waits(canvas);
	check_cursor(canvas, false, ellipses, "cursor deleted right after setting");
	check_cursor(canvas, true, ellipses, "cursor set right after AddChild()");

	// This also gives the pointer the cursor of the window below.
	window->Quit();

	check_server();
	if (sFailures > 0)
		finish(kFailed, "%d checks failed", sFailures);
	finish(kPassed, "all checks passed");
	return kCannotRun;
}
