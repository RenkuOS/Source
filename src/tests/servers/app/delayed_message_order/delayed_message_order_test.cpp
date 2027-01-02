/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file delayed_message_order_test.cpp
	\brief Tests that a delayed message in app_server doesn't hold back others.

	BView::DelayedInvalidate() makes app_server send a message to the window's
	thread in app_server later. One thread sends the delayed messages of all
	applications.

	order: one view asks to be drawn in 3 s, then another one in 0.1 s. The
	second must not wait for the first.

	full port: a window's port in app_server is full when its delayed message
	is due. Meanwhile, a view in another window repeatedly asks to be drawn in
	50 ms. That must not take as long as an attempt to send the message to the
	full port, which was 1 s. Once there is room in the port again, the message
	must still arrive.

	To keep the port full, the test requests more replies than fit into the
	window's reply port, and doesn't read them, so that the window's thread in
	app_server waits. That thread has the window lock for reading then. If
	anything wants to write lock it in that time (moving the mouse may do that),
	all windows wait until the test reads the replies; then the test can't tell.
	If the test exits early, its ports are gone, and app_server continues.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <LinkSender.h>
#include <ServerProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const bigtime_t kLongDelay = 3000000;
static const bigtime_t kShortDelay = 100000;
static const bigtime_t kMaxShortTime = 1000000;
	// Far from both delays, for slow machines.

static const bigtime_t kFullPortDelay = 1000000;
	// The port must be full by then.
static const bigtime_t kProbeDelay = 50000;
static const bigtime_t kMaxProbeTime = 500000;
static const int32 kProbes = 3;

static const bigtime_t kDrawTimeout = 5000000;
static const bigtime_t kTimeout = 50 * 1000000LL;
	// The test takes about 10 seconds at most, if app_server answers.

static const int32 kRedrawMessage = 'rdrw';
	// AS_REDRAW in app_server's Window.h, which does nothing if there is
	// nothing to redraw.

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


class TimedView : public BView {
public:
	TimedView(BRect frame)
		:
		BView(frame, "timed", B_FOLLOW_NONE, B_WILL_DRAW),
		fLastDraw(0)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		atomic_set64(&fLastDraw, system_time());
	}

	//! Returns when it was drawn at or after \a since, or -1 if it wasn't.
	bigtime_t WaitForDraw(bigtime_t since, bigtime_t timeout)
	{
		const bigtime_t end = system_time() + timeout;
		while (true) {
			const bigtime_t drawn = atomic_get64(&fLastDraw);
			if (drawn >= since)
				return drawn;
			if (system_time() > end)
				return -1;
			snooze(1000);
		}
	}

private:
	int64	fLastDraw;
};


/*!	Asks for \a view to be drawn after \a delay. Returns the time at which that
	is due, or -1 if the window is busy.
*/
static bigtime_t
invalidate_later(TimedView* view, bigtime_t delay)
{
	if (view->LockLooperWithTimeout(kDrawTimeout) != B_OK)
		return -1;
	// app_server may be up to 0.25 ms early.
	const bigtime_t due = system_time() + delay - 1000;
	view->DelayedInvalidate(delay);
	view->UnlockLooper();
	return due;
}


//! Returns how long it took until \a view was drawn, or -1 if it wasn't.
static bigtime_t
measure(TimedView* view, bigtime_t delay)
{
	const bigtime_t start = system_time();
	const bigtime_t due = invalidate_later(view, delay);
	if (due < 0)
		return -1;
	const bigtime_t drawn = view->WaitForDraw(due, delay + kDrawTimeout);
	return drawn < 0 ? -1 : drawn - start;
}


static BWindow*
create_window(BRect frame, const char* title)
{
	return new BWindow(frame, title, B_TITLED_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_NOT_RESIZABLE
			| B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE | B_AVOID_FOCUS);
}


static port_id
find_team_port(team_id team, const char* name)
{
	port_info info;
	int32 cookie = 0;
	while (get_next_port_info(team, &cookie, &info) == B_OK) {
		if (strcmp(info.name, name) == 0)
			return info.port;
	}
	finish(kCannotRun, "cannot find the port \"%s\"", name);
	return -1;
}


static bool
is_full(port_id port)
{
	port_info info;
	if (get_port_info(port, &info) != B_OK)
		finish(kCannotRun, "a port of the window is gone");
	return info.queue_count >= info.capacity;
}


static bool
check_order(TimedView* longView, TimedView* shortView)
{
	const bigtime_t due = invalidate_later(longView, kLongDelay);
	const bigtime_t time = measure(shortView, kShortDelay);
	if (due < 0 || time < 0)
		finish(kFailed, "order: the view with the short delay wasn't drawn");
	if (longView->WaitForDraw(due, kLongDelay + kDrawTimeout) < 0)
		finish(kFailed, "order: the view with the long delay wasn't drawn");

	const bool passed = time <= kMaxShortTime;
	printf("order: drawn after %.3f s, asked for %.3f s, while a delay of "
		"%.3f s was pending, limit %.3f s: %s\n", time / 1e6,
		kShortDelay / 1e6, kLongDelay / 1e6, kMaxShortTime / 1e6,
		passed ? "ok" : "WRONG");
	fflush(stdout);
	return passed;
}


/*!	\param serverPort The port of \a window in app_server.
	\param replyPort The port for the replies to \a window.
*/
static bool
check_full_port(BWindow* window, TimedView* view, TimedView* probe,
	port_id serverPort, port_id replyPort)
{
	// The window stays locked, so that its own thread doesn't use the ports.
	if (window->LockWithTimeout(kDrawTimeout) != B_OK)
		finish(kCannotRun, "cannot lock the window");
	const bigtime_t due = system_time() + kFullPortDelay;
	view->DelayedInvalidate(kFullPortDelay);
	view->Sync();

	port_info info;
	if (get_port_info(replyPort, &info) != B_OK || info.queue_count != 0)
		finish(kCannotRun, "the reply port is in use");
	const int32 replies = info.capacity + 1;

	{
		BPrivate::LinkSender sender(serverPort);
		for (int32 i = 0; i < replies; i++)
			sender.StartMessage(AS_SYNC);
		if (sender.Flush(kDrawTimeout) != B_OK)
			finish(kCannotRun, "cannot ask for replies");
	}
	while (!is_full(replyPort)) {
		if (system_time() > due)
			finish(kCannotRun, "the reply port isn't full in time");
		snooze(1000);
	}

	status_t status = B_OK;
	while (status == B_OK && system_time() < due) {
		BPrivate::LinkSender sender(serverPort);
		sender.StartMessage(kRedrawMessage);
		status = sender.Flush(0);
	}
	if (status != B_WOULD_BLOCK || !is_full(serverPort) || system_time() >= due)
		finish(kCannotRun, "the window's port isn't full in time");

	// Let the first attempt to send the message begin.
	snooze_until(due + 100000, B_SYSTEM_TIMEBASE);

	bigtime_t times[kProbes];
	bigtime_t fastest = B_INFINITE_TIMEOUT;
	for (int32 i = 0; i < kProbes; i++) {
		times[i] = measure(probe, kProbeDelay);
		if (times[i] < fastest)
			fastest = times[i];
		if (fastest < 0)
			break;
	}
	const bool wasFull = is_full(serverPort) && is_full(replyPort);

	const bigtime_t released = system_time();
	for (int32 i = 0; i < replies; i++) {
		int32 code;
		char buffer[64];
		ssize_t size;
		do {
			size = read_port_etc(replyPort, &code, buffer, sizeof(buffer),
				B_RELATIVE_TIMEOUT, kDrawTimeout);
		} while (size == B_INTERRUPTED);
		if (size < 0)
			finish(kFailed, "full port: no reply: %s", strerror(size));
	}
	window->Unlock();

	if (fastest < 0) {
		finish(kCannotRun, "full port: the other window wasn't drawn at all, "
			"something else waits for the window lock");
	}
	if (!wasFull)
		finish(kCannotRun, "full port: the ports didn't stay full");

	bool passed = fastest <= kMaxProbeTime;
	printf("full port: another window drawn after");
	for (int32 i = 0; i < kProbes; i++)
		printf(" %.3f", times[i] / 1e6);
	printf(" s, asked for %.3f s, limit for the fastest %.3f s: %s\n",
		kProbeDelay / 1e6, kMaxProbeTime / 1e6, passed ? "ok" : "WRONG");

	const bigtime_t drawn = view->WaitForDraw(released, kDrawTimeout);
	if (drawn < 0) {
		printf("full port: its own message never arrived: WRONG\n");
		passed = false;
	} else {
		printf("full port: its own message arrived %.3f s after there was "
			"room: ok\n", (drawn - released) / 1e6);
	}
	fflush(stdout);
	return passed;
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
	BApplication app("application/x-vnd.Renku-DelayedMessageOrder", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	// app_server names the port after the window. The reply ports all have the
	// same name, so look for it while there is only one window.
	char title[B_OS_NAME_LENGTH];
	snprintf(title, sizeof(title), "delayed %d", (int)getpid());
	BWindow* fullWindow = create_window(BRect(60, 60, 220, 120), title);
	const port_id serverPort = find_team_port(sServer, title);
	const port_id replyPort = find_team_port(getpid(), "w<app_server");
	TimedView* fullView = new TimedView(fullWindow->Bounds());
	fullWindow->AddChild(fullView);
	fullWindow->Show();

	BWindow* window = create_window(BRect(280, 60, 440, 120), "delayed");
	TimedView* longView = new TimedView(BRect(0, 0, 60, 60));
	TimedView* shortView = new TimedView(BRect(80, 0, 140, 60));
	window->AddChild(longView);
	window->AddChild(shortView);
	window->Show();

	if (fullView->WaitForDraw(1, kDrawTimeout) < 0
		|| longView->WaitForDraw(1, kDrawTimeout) < 0
		|| shortView->WaitForDraw(1, kDrawTimeout) < 0) {
		finish(kCannotRun, "the windows aren't visible");
	}
	snooze(500000);

	const bigtime_t time = measure(shortView, kShortDelay);
	if (time < 0 || time > kMaxShortTime) {
		finish(kCannotRun, "a delay of %.3f s alone took %.3f s",
			kShortDelay / 1e6, time / 1e6);
	}
	printf("alone: drawn after %.3f s, asked for %.3f s\n", time / 1e6,
		kShortDelay / 1e6);
	fflush(stdout);
	atomic_set(&sFailureResult, kFailed);

	const bool orderPassed = check_order(longView, shortView);
	const bool fullPortPassed = check_full_port(fullWindow, fullView, shortView,
		serverPort, replyPort);
	check_server();

	if (!orderPassed || !fullPortPassed)
		finish(kFailed, "delayed messages hold back others, or get lost");
	finish(kPassed, "delayed messages don't hold back others");
	return kCannotRun;
}
