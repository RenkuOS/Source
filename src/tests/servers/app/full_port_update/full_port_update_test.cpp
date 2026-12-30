/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file full_port_update_test.cpp
	\brief Tests that a window is drawn again when its message port was full
		at the time it had to be.

	app_server asks a window to draw with an _UPDATE_ message, and doesn't wait
	when there is no room for it in the port of the window. This program fills
	the port of its window from the window thread, which then can't read it, and
	so makes sure that such a message is lost:

	- The message that follows an Invalidate(). If app_server doesn't send it
	  again, the window stays as it is until something else invalidates it.
	- The message for what was invalidated during an update, which is sent when
	  that update ends. If app_server takes this one for sent, it never sends
	  another one, and the window isn't drawn anymore at all.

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
#include <MessengerPrivate.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const uint32 kInvalidateWhenFull = 'invl';
static const uint32 kInvalidateInUpdate = 'invu';

static const bigtime_t kTimeout = 45 * 1000000LL;
	// for everything, should a wait in libbe never end
static const bigtime_t kWaitTimeout = 5 * 1000000LL;
	// An answer takes milliseconds, this is for a slow machine under load.

static team_id sServer = -1;
static int32 sFailureResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;


/*!	Prints the result and exits at once: the other threads may be waiting for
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

		// By default, debug_server doesn't kill a crashed app_server, but
		// keeps it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(atomic_get(&sFailureResult), "app_server is gone");
		if (info.debugger_nub_thread >= 0) {
			finish(atomic_get(&sFailureResult),
				"app_server is in the debugger");
		}
	}
	finish(atomic_get(&sFailureResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


static bool
is_full(port_id port)
{
	port_info info;
	return get_port_info(port, &info) == B_OK
		&& info.queue_count >= info.capacity;
}


/*!	Leaves no room in the port of the window. The looper ignores messages
	without data.
*/
static void
fill_port(port_id port)
{
	status_t status;
	do {
		status = write_port_etc(port, 'fill', NULL, 0, B_RELATIVE_TIMEOUT, 0);
	} while (status == B_OK || status == B_INTERRUPTED);

	if (status != B_WOULD_BLOCK || !is_full(port))
		finish(kCannotRun, "cannot fill the port: %s", strerror(status));
}


/*!	Waits until \a value is at least \a minimum. */
static bool
wait_for(int32* value, int32 minimum)
{
	const bigtime_t end = system_time() + kWaitTimeout;
	while (atomic_get(value) < minimum) {
		if (system_time() > end)
			return false;
		snooze(10000);
	}
	return true;
}


class TestView : public BView {
public:
	TestView(BRect frame)
		:
		BView(frame, "view", B_FOLLOW_ALL, B_WILL_DRAW),
		fInvalidate(false),
		fDraws(0)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		if (fInvalidate) {
			fInvalidate = false;
			Invalidate();
		}
		atomic_add(&fDraws, 1);
	}

	bool	fInvalidate;
	int32	fDraws;
};


class TestWindow : public BWindow {
public:
	TestWindow()
		:
		BWindow(BRect(60, 60, 160, 160), "Full port test",
			B_TITLED_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL,
			B_NOT_CLOSABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS),
		fView(new TestView(Bounds())),
		fPort(-1),
		fBusyInUpdate(false),
		fDrawsWhenBusy(0),
		fBusyCount(0)
	{
		BMessenger messenger(this);
		fPort = BMessenger::Private(messenger).Port();
		AddChild(fView);
	}

	virtual void DispatchMessage(BMessage* message, BHandler* handler)
	{
		if (message->what == kInvalidateWhenFull) {
			fill_port(fPort);
			fView->Invalidate();
			_StayBusy();
		} else if (message->what == kInvalidateInUpdate) {
			fBusyInUpdate = true;
			fView->Invalidate();
		} else if (message->what == _UPDATE_ && fBusyInUpdate) {
			fBusyInUpdate = false;
			fView->fInvalidate = true;
			fill_port(fPort);
			BWindow::DispatchMessage(message, handler);
			_StayBusy();
		} else
			BWindow::DispatchMessage(message, handler);
	}

	/*!	Sends \a command, and returns whether the window was drawn after it was
		busy.
	*/
	bool Check(uint32 command)
	{
		const int32 count = atomic_get(&fBusyCount);
		PostMessage(command);
		if (!wait_for(&fBusyCount, count + 1))
			finish(kCannotRun, "the window thread did not get busy");
		return wait_for(&fView->fDraws, fDrawsWhenBusy + 1);
	}

	/*!	Returns whether Invalidate() still works. */
	bool CheckInvalidate()
	{
		if (!Lock())
			finish(kCannotRun, "cannot lock the window");
		const int32 draws = atomic_get(&fView->fDraws);
		fView->Invalidate();
		Unlock();
		return wait_for(&fView->fDraws, draws + 1);
	}

	TestView*	fView;

private:
	void _StayBusy()
	{
		// app_server has handled everything after this. When compositing, it
		// waits for the next frame before it asks for another update.
		Sync();
		snooze(500000);
		if (!is_full(fPort))
			finish(kCannotRun, "the port did not stay full");
		fDrawsWhenBusy = atomic_get(&fView->fDraws);
		atomic_add(&fBusyCount, 1);
	}

	port_id		fPort;
	bool		fBusyInUpdate;
	int32		fDrawsWhenBusy;
	int32		fBusyCount;
};


int
main()
{
	status_t status;
	BApplication app("application/x-vnd.Renku-FullPortUpdate", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (sServer < 0 || thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot watch app_server");

	TestWindow* window = new TestWindow();
	window->Show();

	// Until the window is drawn, and nothing asks for it anymore.
	if (!wait_for(&window->fView->fDraws, 1))
		finish(kCannotRun, "the window is not drawn, is it visible?");
	snooze(1000000);
	if (!window->CheckInvalidate())
		finish(kCannotRun, "Invalidate() does nothing");
	snooze(500000);
	atomic_set(&sFailureResult, kFailed);

	const bool first = window->Check(kInvalidateWhenFull);
	printf("invalidated with a full port: %s\n",
		first ? "drawn later, ok" : "NOT DRAWN");
	fflush(stdout);
	snooze(500000);

	const bool second = window->Check(kInvalidateInUpdate);
	printf("invalidated in an update with a full port: %s\n",
		second ? "drawn later, ok" : "NOT DRAWN");
	const bool third = window->CheckInvalidate();
	printf("invalidated after that: %s\n",
		third ? "drawn, ok" : "NOT DRAWN, the window is dead");

	if (!first || !second || !third)
		finish(kFailed, "a window is not drawn after its port was full");
	finish(kPassed, "a window is drawn after its port was full");
	return kCannotRun;
}
