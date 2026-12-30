/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_lock_gaps_test.cpp
	\brief Tests that a window being redrawn doesn't keep others from drawing.

	When a window appears, app_server draws its frame and background before it
	handles the next message of that window. All windows can draw meanwhile,
	unless it already holds the window lock for writing, because the next
	message (such as a new title) needs that.

	A second thread hides and shows a window whose background is slow to draw,
	and sends two more messages each time, in one of two orders:

	- color, title: the redraw comes before a message that only needs the lock
	  for reading. This is the reference.
	- title, color: the redraw comes before one that needs it for writing.

	The work is the same. The main thread counts how often it can draw to
	another window and sync. If the redraw doesn't lock out other windows, the
	order makes no difference, a ratio of 1. If it does, only a few draws fit
	between two redraws, a ratio of about 0.1 or less.

	The messages are sent without waiting for app_server, so that the next one
	is in the port already when the window appears. Otherwise app_server's own
	redraw message could come first, so the test checks that messages were
	still waiting when the last one had been sent.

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
#include <Window.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const int32 kRounds = 4;
static const int32 kCycles = 60;
	// 240 messages, more than the 100 that fit into the port of a window
static const double kMinRatio = 0.5;
static const double kMinDrawsPerCycle = 20;
static const double kMinWaitingCycles = 3;

// Usually a few seconds. The rest is for a slow machine under load.
static const bigtime_t kTimeout = 50 * 1000000LL;

struct redraw_job {
	BWindow*	window;
	bool		titleFirst;
	double		waitingCycles;
	int32		done;
};

static team_id sServer = -1;
static int32 sFailureResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe.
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


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);

		// By default, debug_server doesn't kill a crashed app_server, but keeps
		// it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(atomic_get(&sFailureResult), "app_server is gone");
		if (info.debugger_nub_thread >= 0)
			finish(atomic_get(&sFailureResult), "app_server is in the debugger");
	}
	finish(atomic_get(&sFailureResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


static BWindow*
create_window(BRect frame)
{
	BWindow* window = new BWindow(frame, "window lock test", B_TITLED_WINDOW,
		B_NOT_CLOSABLE | B_NOT_RESIZABLE | B_NOT_ZOOMABLE | B_AVOID_FOCUS);
	window->AddChild(new BView(window->Bounds(), "view", B_FOLLOW_ALL,
		B_WILL_DRAW));
	return window;
}


static status_t
redraw_window(void* data)
{
	redraw_job* job = (redraw_job*)data;
	BWindow* window = job->window;

	// The window stays locked, so that it doesn't answer update requests.
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	BView* view = window->ChildAt(0);

	const bigtime_t start = system_time();
	for (int32 i = 0; i < kCycles; i++) {
		window->Hide();
		window->Show();
		if (job->titleFirst)
			window->SetTitle("window lock test");
		view->SetHighColor(i + 1, 0, 0);
			// always another one, or nothing would be sent
		view->Flush();
		if (!job->titleFirst)
			window->SetTitle("window lock test");
	}
	const bigtime_t sent = system_time();
	window->Sync();
	const bigtime_t end = system_time();
	window->Unlock();

	job->waitingCycles = (double)(end - sent) * kCycles / (end - start);
	atomic_set(&job->done, 1);
	return B_OK;
}


/*!	Returns how often \a view could draw and sync for each time the other window
	was redrawn.
*/
static double
count_draws(BView* view, BWindow* redrawn, bool titleFirst)
{
	redraw_job job = { redrawn, titleFirst, 0, 0 };
	thread_id thread = spawn_thread(redraw_window, "redraw window",
		B_NORMAL_PRIORITY, &job);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start a thread");

	const bigtime_t start = system_time();
	int32 draws = 0;
	while (atomic_get(&job.done) == 0) {
		view->FillRect(BRect(0, 0, 3, 3));
		view->Sync();
		draws++;
	}
	const bigtime_t elapsed = system_time() - start;

	status_t status;
	wait_for_thread(thread, &status);

	const double result = (double)draws / kCycles;
	printf("%s: %.1f draws per redraw of %.2f ms, %.0f redraws were waiting\n",
		titleFirst ? "title, color" : "color, title", result,
		elapsed / 1000.0 / kCycles, job.waitingCycles);
	fflush(stdout);

	if (job.waitingCycles < kMinWaitingCycles)
		finish(kCannotRun, "app_server handled the messages as they came");
	return result;
}


int
main()
{
	system_info systemInfo;
	if (get_system_info(&systemInfo) != B_OK || systemInfo.cpu_count < 2)
		finish(kCannotRun, "windows only draw at the same time with two CPUs");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-WindowLockGaps", &status);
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

	// Many tiny tiles make a small background slow to draw.
	BBitmap tile(BRect(0, 0, 1, 1), B_RGB32);
	if (tile.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	memset(tile.Bits(), 216, tile.BitsLength());

	BWindow* redrawn = create_window(BRect(220, 80, 379, 199));
	redrawn->ChildAt(0)->SetViewBitmap(&tile, B_FOLLOW_LEFT_TOP, B_TILE_BITMAP);
	redrawn->Show();

	BWindow* window = create_window(BRect(60, 80, 159, 179));
	window->Show();
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	BView* view = window->ChildAt(0);
	view->Sync();
	atomic_set(&sFailureResult, kFailed);

	// They take turns, so that a disturbance from outside hits both.
	double reference = 0;
	double titleFirst = 0;
	for (int32 i = 0; i < kRounds; i++) {
		reference += count_draws(view, redrawn, false) / kRounds;
		titleFirst += count_draws(view, redrawn, true) / kRounds;
	}

	window->Quit();
	if (redrawn->Lock())
		redrawn->Quit();

	if (reference < kMinDrawsPerCycle) {
		finish(kCannotRun, "only %.1f draws per redraw, too few to tell",
			reference);
	}
	const double ratio = titleFirst / reference;
	if (ratio < kMinRatio) {
		finish(kFailed, "a redraw locks out other windows, ratio %.3f, limit "
			"%.2f", ratio, kMinRatio);
	}
	finish(kPassed, "a redraw doesn't lock out other windows, ratio %.3f, "
		"limit %.2f", ratio, kMinRatio);
	return kCannotRun;
}
