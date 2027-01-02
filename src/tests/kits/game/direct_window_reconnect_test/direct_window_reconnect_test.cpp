/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_reconnect_test.cpp
	\brief Tests that direct windows connect to a restarted app_server.

	app_server isn't restarted. The test deletes the two semaphores of its own
	window, as they vanish with app_server, and makes libbe believe that its
	app_server is gone. libbe then drops the connection and connects again.
	Other programs are not affected.

	A small window appears, which covers the screen for a moment in one of the
	cases. The screen mode doesn't change.

	This tests libbe.so and libgame.so. To test ones that aren't installed, put
	their directory first in LIBRARY_PATH; the test prints which ones it uses.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Message.h>
#include <OS.h>
#include <Region.h>
#include <image.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>

// for BWindow::fLink and the semaphores of BDirectWindow
#define private public
#define protected public
#include <Window.h>
#include <DirectWindow.h>
#undef protected
#undef private


static const bigtime_t kStepTimeout = 5 * 1000000LL;

static int sFailures;
static team_id sServer = -1;

// These outlive the window.
static char sEvents[64];
	// 'X' for each B_DIRECT_STOP, 'S' for each B_DIRECT_START
static int32 sEventCount;
static int32 sBadBuffers;
static int32 sWritten;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 90 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
skip(const char* reason)
{
	printf("SKIP: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
report(const char* name, bool passed)
{
	printf("%s: %s\n", passed ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!passed)
		sFailures++;
}


class TestWindow : public BDirectWindow {
public:
	TestWindow(bool locks)
		:
		BDirectWindow(BRect(150, 150, 249, 219), "direct reconnect",
			B_TITLED_WINDOW, B_AVOID_FOCUS),
		fLocks(locks)
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		const int32 mode = info->buffer_state & B_DIRECT_MODE_MASK;
		if (mode == B_DIRECT_STOP) {
			if (fLocks) {
				// The window's thread is busy with reconnecting by then.
				snooze(300000);
				if (Lock())
					Unlock();
			}
			_AddEvent('X');
			return;
		}

		_WritePixel(info);
		if (mode == B_DIRECT_START)
			_AddEvent('S');
	}

private:
	static void _AddEvent(char event)
	{
		const int32 index = atomic_get(&sEventCount);
		if (index < (int32)sizeof(sEvents) - 1) {
			sEvents[index] = event;
			atomic_add(&sEventCount, 1);
		}
	}

	//!	Writes to the first visible pixel, if that is inside of the area.
	static void _WritePixel(const direct_buffer_info* info)
	{
		if (info->clip_list_count == 0)
			return;

		const clipping_rect& clip = info->clip_list[0];
		area_info area;
		if (info->bits == NULL || clip.left < 0 || clip.top < 0
			|| get_area_info(area_for(info->bits), &area) != B_OK) {
			atomic_add(&sBadBuffers, 1);
			return;
		}
		const uint64 offset = (uint8*)info->bits - (uint8*)area.address
			+ (uint64)clip.top * info->bytes_per_row
			+ (uint64)clip.left * (info->bits_per_pixel / 8);
		if (offset >= area.size || (area.protection & B_WRITE_AREA) == 0) {
			atomic_add(&sBadBuffers, 1);
			return;
		}

		volatile uint8* pixel = (uint8*)area.address + (size_t)offset;
		const uint8 old = *pixel;
		const uint8 inverted = (uint8)~old;
		*pixel = inverted;
		if (*pixel != inverted)
			atomic_add(&sBadBuffers, 1);
		*pixel = old;
		atomic_add(&sWritten, 1);
	}

private:
	bool	fLocks;
};


static void
clear_events()
{
	atomic_set(&sEventCount, 0);
	memset(sEvents, 0, sizeof(sEvents));
	atomic_set(&sWritten, 0);
}


//!	Waits until the last of at least \a count events is a B_DIRECT_START.
static bool
wait_for_start(int32 count)
{
	const bigtime_t end = system_time() + kStepTimeout;
	while (true) {
		const int32 events = atomic_get(&sEventCount);
		if (events >= count && sEvents[events - 1] == 'S')
			break;
		if (system_time() > end)
			return false;
		snooze(5000);
	}
	// time for an event too many
	snooze(200000);
	return true;
}


static bool
wait_for_frame(BWindow* window, BRect frame, bool equal)
{
	const bigtime_t end = system_time() + kStepTimeout;
	while (true) {
		if (!window->Lock())
			skip("cannot lock the window");
		const bool done = (window->Frame() == frame) == equal;
		window->Unlock();
		if (done || system_time() > end)
			return done;
		snooze(5000);
	}
}


static TestWindow*
open_window(bool locks)
{
	clear_events();
	TestWindow* window = new TestWindow(locks);
	window->Show();
	if (!wait_for_start(1))
		skip("no direct connection, app_server may not support it here");
	return window;
}


static void
check_semaphore(sem_id sem, const char* name)
{
	sem_info info;
	if (get_sem_info(sem, &info) != B_OK || info.team != sServer
		|| strcmp(info.name, name) != 0) {
		skip("the window's semaphores are not those of app_server");
	}
}


//!	Pretends that app_server was restarted.
static void
reconnect(TestWindow* window)
{
	if (!window->Lock())
		skip("cannot lock the window");
	clear_events();
	check_semaphore(window->fDisableSem, "direct sem");
	check_semaphore(window->fDisableSemAck, "direct sem ack");
	delete_sem(window->fDisableSemAck);
	delete_sem(window->fDisableSem);
	window->fLink->SetTargetTeam(-1);
	window->Unlock();

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() != sServer)
		skip("cannot connect to app_server again");
}


static bool
closes(BWindow* window)
{
	const thread_id thread = window->Thread();
	window->PostMessage(B_QUIT_REQUESTED);
	const bigtime_t end = system_time() + kStepTimeout;
	thread_info info;
	while (get_thread_info(thread, &info) == B_OK) {
		if (system_time() > end)
			return false;
		snooze(5000);
	}
	return true;
}


/*!	Reconnects the window, and checks what it is told.
	Returns whether it has direct access again.
*/
static bool
test_reconnect(TestWindow* window, const char* name)
{
	reconnect(window);
	const bool started = wait_for_start(2);
	const bool passed = started && strcmp(sEvents, "XS") == 0;
	printf("events: \"%s\", pixels written: %d\n", sEvents,
		(int)atomic_get(&sWritten));
	report(name, passed);
	return started;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(90);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DirectWindowReconnect", &status);
	if (status != B_OK)
		skip("cannot connect to app_server");
	sServer = BApplication::Private::ServerLink()->TargetTeam();

	int32 cookie = 0;
	image_info image;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
		if (strstr(image.name, "libgame.so") != NULL
			|| strstr(image.name, "libbe.so") != NULL) {
			printf("testing %s\n", image.name);
		}
	}

	TestWindow* window = open_window(false);
	if (test_reconnect(window, "a stop and a start after a restart"))
		test_reconnect(window, "the same after another one");
	report("the window closes", closes(window));

	window = open_window(true);
	test_reconnect(window, "DirectConnected() locks the window");
	report("that window closes", closes(window));

	window = open_window(false);
	if (!window->Lock())
		skip("cannot lock the window");
	const BRect frame = window->Frame();
	window->Unlock();
	if (window->SetFullScreen(true) != B_OK
		|| !wait_for_frame(window, frame, false)) {
		skip("cannot enter full screen");
	}
	reconnect(window);
	const bool started = wait_for_start(2);
	printf("events: \"%s\"\n", sEvents);
	report("a restart in full screen", started
		&& strncmp(sEvents, "XS", 2) == 0 && window->IsFullScreen()
		&& wait_for_frame(window, frame, false));
	report("leaving full screen after that",
		window->SetFullScreen(false) == B_OK && !window->IsFullScreen()
			&& wait_for_frame(window, frame, true));
	report("the full screen window closes", closes(window));

	report("all buffers could be used", atomic_get(&sBadBuffers) == 0);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	fflush(stdout);
	// A window that can't be closed would block a regular exit.
	_exit(sFailures == 0 ? 0 : 1);
}
