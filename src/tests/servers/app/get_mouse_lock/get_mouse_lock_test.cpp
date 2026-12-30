/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file get_mouse_lock_test.cpp
	\brief Tests that applications polling BView::GetMouse() don't keep the
		other windows from drawing.

	app_server handles most requests of a window with the window lock held for
	reading, so that all windows can draw at the same time. A request that takes
	it for writing waits for all drawing to end, and everything that comes later
	waits behind it.

	This program counts how often it can draw to its window and sync, while
	three other applications (more instances of this program) are busy. One of
	them draws all the time, and so holds the lock for reading for milliseconds
	at once. The other two make one of these requests in a loop:

	- Sync(), which takes the lock for reading. This is the reference: it costs
	  as much CPU time as GetMouse().
	- SetSizeLimits() with the limits the window has already, which takes the
	  lock for writing. This shows what a writer does to the drawing rate on
	  this machine; if it does nothing, the test can't tell and doesn't pass.
	- BView::GetMouse() without looking at the message queue, so that each call
	  asks app_server.

	If GetMouse() only reads, the drawing rate is about that of Sync(), a ratio
	of 1. If it writes, the program draws once or twice each time the busy
	application lets go of the lock, a ratio of a few percent. The limit of 0.5
	is far from both; the kinds of load take turns, so that a disturbance from
	outside hits all of them.

	It also compares the results of GetMouse() with those of get_mouse(), which
	doesn't go through the window.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <View.h>
#include <Window.h>
#include <image.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum {
	kSync,
	kSizeLimits,
	kGetMouse,
	kLoadCount
};

static const char* const kLoadNames[kLoadCount]
	= { "Sync()", "SetSizeLimits()", "GetMouse()" };

static const char* const kSignature = "application/x-vnd.Renku-GetMouseLock";

static const int32 kPollerCount = 2;
static const int32 kChildCount = kPollerCount + 1;
	// The last one draws.
static const int32 kRounds = 5;
static const bigtime_t kSettleTime = 100000;
static const bigtime_t kMeasureTime = 700000;
static const int32 kPositionChecks = 200;

static const double kMinMouseRatio = 0.5;
static const double kMaxWriterRatio = 0.25;

// The test takes about 15 seconds. The rest is for starting four applications
// on a slow machine under load.
static const bigtime_t kTimeout = 50 * 1000000LL;
static const bigtime_t kStartTimeout = 20 * 1000000LL;

struct shared_data {
	int32	load;
	int32	counts[kChildCount];
};

static shared_data* sShared;
static team_id sServer = -1;
static int32 sFailureResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe. The other instances notice, and exit as well.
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
		finish(atomic_get(&sFailureResult), "app_server is gone");
	if (info.debugger_nub_thread >= 0)
		finish(atomic_get(&sFailureResult), "app_server is in the debugger");
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		if (sServer >= 0)
			check_server();
	}
	finish(atomic_get(&sFailureResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


static BWindow*
create_window(BPoint leftTop, float size)
{
	BRect frame(leftTop, leftTop + BPoint(size, size));
	BWindow* window = new BWindow(frame, "GetMouse() test", B_TITLED_WINDOW,
		B_NOT_CLOSABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS);
	BView* view = new BView(window->Bounds(), "view", B_FOLLOW_ALL,
		B_WILL_DRAW);
	window->AddChild(view);
	return window;
}


// #pragma mark - the other applications


static status_t
exit_with_parent(void* data)
{
	const thread_id parent = (thread_id)(addr_t)data;
	status_t status;
	while (wait_for_thread(parent, &status) == B_INTERRUPTED)
		;
	_exit(0);
	return B_OK;
}


static void
poll_server(BWindow* window, int32* count)
{
	// The window stays hidden, app_server handles its requests nevertheless.
	BView* view = window->ChildAt(0);
	window->Lock();
	while (true) {
		switch (atomic_get(&sShared->load)) {
			case kSync:
				window->Sync();
				break;
			case kSizeLimits:
			{
				float minWidth, maxWidth, minHeight, maxHeight;
				window->GetSizeLimits(&minWidth, &maxWidth, &minHeight,
					&maxHeight);
				window->SetSizeLimits(minWidth, maxWidth, minHeight, maxHeight);
				break;
			}
			case kGetMouse:
			{
				BPoint where;
				uint32 buttons;
				view->GetMouse(&where, &buttons, false);
				break;
			}
		}
		atomic_add(count, 1);
	}
}


static void
keep_drawing(BWindow* window, int32* count)
{
	BView* view = window->ChildAt(0);
	window->Show();
	while (window->Lock()) {
		view->SetDrawingMode(B_OP_ALPHA);
		view->SetHighColor(0, 80, 160, 20);
		// app_server handles up to 70 of them, or 10 ms, without unlocking.
		for (int32 i = 0; i < 200; i++)
			view->FillEllipse(view->Bounds());
		view->Sync();
		window->Unlock();
		atomic_add(count, 1);
	}
}


static int
run_child(area_id sharedArea, int32 index)
{
	area_info info;
	if (get_area_info(sharedArea, &info) != B_OK
		|| clone_area("get mouse test", (void**)&sShared, B_ANY_ADDRESS,
			B_READ_AREA | B_WRITE_AREA, sharedArea) < 0) {
		return kCannotRun;
	}

	// The main thread of a team has the ID of the team.
	thread_id thread = spawn_thread(exit_with_parent, "exit with parent",
		B_NORMAL_PRIORITY, (void*)(addr_t)info.team);
	if (thread < 0 || resume_thread(thread) != B_OK)
		return kCannotRun;

	BApplication app(kSignature);
	BWindow* window = create_window(BPoint(60, 60), 250);
	if (index < kPollerCount)
		poll_server(window, &sShared->counts[index]);
	else
		keep_drawing(window, &sShared->counts[index]);
	return kCannotRun;
}


static void
start_children(const char* path)
{
	area_id area = create_area("get mouse test", (void**)&sShared,
		B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0)
		finish(kCannotRun, "cannot create an area: %s", strerror(area));
	memset(sShared, 0, sizeof(shared_data));

	for (int32 i = 0; i < kChildCount; i++) {
		char areaString[16];
		char indexString[16];
		snprintf(areaString, sizeof(areaString), "%d", (int)area);
		snprintf(indexString, sizeof(indexString), "%d", (int)i);
		const char* args[] = { path, areaString, indexString, NULL };
		thread_id thread = load_image(3, args, (const char**)environ);
		if (thread < 0 || resume_thread(thread) != B_OK)
			finish(kCannotRun, "cannot start %s again", path);
	}

	const bigtime_t end = system_time() + kStartTimeout;
	for (int32 i = 0; i < kChildCount; i++) {
		while (atomic_get(&sShared->counts[i]) == 0) {
			if (system_time() > end)
				finish(kCannotRun, "application %d does nothing", (int)i);
			snooze(10000);
		}
	}
}


// #pragma mark - the checks


/*!	Compares BView::GetMouse() with get_mouse(), while the others poll, too.
	If the mouse moves in between, the result doesn't count.
*/
static bool
check_position(BView* view)
{
	int32 compared = 0;
	int32 wrong = 0;
	BPoint before;
	for (int32 i = 0; i < kPositionChecks; i++) {
		BPoint where;
		BPoint after;
		uint32 buttons, buttonsBefore, buttonsAfter;
		if (get_mouse(&before, &buttonsBefore) != B_OK)
			finish(kCannotRun, "get_mouse() failed");
		view->GetMouse(&where, &buttons, false);
		view->ConvertToScreen(&where);
		if (get_mouse(&after, &buttonsAfter) != B_OK)
			finish(kCannotRun, "get_mouse() failed");
		if (before != after || buttonsBefore != buttonsAfter)
			continue;

		compared++;
		// Converting the position to the view and back may round it.
		if (fabs(where.x - before.x) > 0.01 || fabs(where.y - before.y) > 0.01
			|| buttons != buttonsBefore) {
			if (wrong++ == 0) {
				printf("position: GetMouse() returned (%g, %g), buttons %#x, "
					"expected (%g, %g), buttons %#x\n", where.x, where.y,
					(unsigned)buttons, before.x, before.y,
					(unsigned)buttonsBefore);
			}
		}
	}

	if (compared == 0)
		finish(kCannotRun, "the mouse never stood still");
	printf("position: mouse at (%g, %g), %d of %d results compared, %d wrong: "
		"%s\n", before.x, before.y, (int)compared, (int)kPositionChecks,
		(int)wrong, wrong == 0 ? "ok" : "WRONG");
	fflush(stdout);
	return wrong == 0;
}


int
main(int argc, char** argv)
{
	if (argc == 3)
		return run_child(atoi(argv[1]), atoi(argv[2]));
	if (argc != 1)
		finish(kCannotRun, "usage: %s", argv[0]);

	system_info systemInfo;
	if (get_system_info(&systemInfo) != B_OK || systemInfo.cpu_count < 2)
		finish(kCannotRun, "windows only draw at the same time with two CPUs");

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app(kSignature, &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	start_children(argv[0]);

	BWindow* window = create_window(BPoint(360, 60), 100);
	BView* view = window->ChildAt(0);
	window->Show();
	atomic_set(&sFailureResult, kFailed);

	// Rates are per second, summed up over all rounds.
	double drawRates[kLoadCount] = { 0.0 };
	double pollRates[kLoadCount] = { 0.0 };
	bool passed = true;

	for (int32 round = 0; round < kRounds; round++) {
		for (int32 load = 0; load < kLoadCount; load++) {
			atomic_set(&sShared->load, load);
			snooze(kSettleTime);

			if (!window->Lock())
				finish(kCannotRun, "cannot lock the window");
			if (round == 0 && load == kGetMouse)
				passed = check_position(view);

			int32 before[kChildCount];
			for (int32 i = 0; i < kChildCount; i++)
				before[i] = atomic_get(&sShared->counts[i]);
			int32 draws = 0;
			const bigtime_t start = system_time();
			bigtime_t elapsed;
			do {
				view->FillRect(BRect(0, 0, 3, 3));
				view->Sync();
				draws++;
				elapsed = system_time() - start;
			} while (elapsed < kMeasureTime);
			window->Unlock();
			check_server();

			int32 polls = 0;
			for (int32 i = 0; i < kPollerCount; i++) {
				const int32 count = atomic_get(&sShared->counts[i]) - before[i];
				if (count == 0)
					finish(kCannotRun, "application %d stopped", (int)i);
				polls += count;
			}

			const double drawRate = draws * 1000000.0 / elapsed;
			const double pollRate = polls * 1000000.0 / elapsed;
			printf("round %d: %7.0f draws/s with %7.0f %s/s\n", (int)round + 1,
				drawRate, pollRate, kLoadNames[load]);
			fflush(stdout);
			drawRates[load] += drawRate;
			pollRates[load] += pollRate;
		}
	}

	for (int32 load = 0; load < kLoadCount; load++) {
		printf("average: %7.0f draws/s with %7.0f %s/s, ratio %.3f\n",
			drawRates[load] / kRounds, pollRates[load] / kRounds,
			kLoadNames[load], drawRates[load] / drawRates[kSync]);
	}

	const double writerRatio = drawRates[kSizeLimits] / drawRates[kSync];
	const double mouseRatio = drawRates[kGetMouse] / drawRates[kSync];
	if (!passed)
		finish(kFailed, "GetMouse() returns something else than get_mouse()");
	if (writerRatio > kMaxWriterRatio) {
		finish(kCannotRun, "a request that takes the lock for writing leaves a "
			"ratio of %.3f, more than %.2f", writerRatio, kMaxWriterRatio);
	}
	if (mouseRatio < kMinMouseRatio) {
		finish(kFailed, "polling GetMouse() slows down other windows, ratio "
			"%.3f, limit %.2f", mouseRatio, kMinMouseRatio);
	}
	finish(kPassed, "polling GetMouse() doesn't slow down other windows, ratio "
		"%.3f, limit %.2f", mouseRatio, kMinMouseRatio);
	return kCannotRun;
}
