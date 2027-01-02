/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_lost_server_test.cpp
	\brief Tests that BDirectWindow survives the loss of app_server.

	When app_server goes away, so do the two semaphores it shares with a direct
	window. This test doesn't touch app_server itself: it deletes the two
	semaphores of its own window, which looks the same to libgame.so. The
	running app_server then only drops the direct connection of that window.
	The window must get B_DIRECT_STOP exactly once, and it must be possible to
	close it.

	To test a libgame.so that isn't installed, put its directory first in
	LIBRARY_PATH; the test prints which one it uses.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <Region.h>
#include <Window.h>
#include <image.h>

#include <AppServerLink.h>

// The test needs the window's own semaphores and buffer info.
#define private public
#include <DirectWindow.h>
#undef private


enum fault {
	kWhileWaiting,
	kWhileConnecting,
	kNoBuffer,
	kWhileStopped,

	kFaultCount
};

static const char* const kFaultNames[] = {
	"lost while waiting for the server",
	"lost during DirectConnected()",
	"the buffer cannot be cloned",
	"lost while already stopped"
};

static const bigtime_t kStepTimeout = 5 * 1000000LL;
static const bigtime_t kTimeout = 90 * 1000000LL;

static team_id sServer = -1;

// These outlive the window.
static int32 sStarts;
static int32 sStops;
static int32 sLastMode;


//!	Exits at once: a window that can't be closed would block a regular exit.
static void
finish(int result, const char* text)
{
	printf("%s: %s\n", result == 0 ? "PASS" : result == 1 ? "FAIL" : "SKIP",
		text);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	snooze(kTimeout);
	finish(1, "the test hangs");
	return B_OK;
}


static bool
wait_for_count(int32* counter)
{
	const bigtime_t end = system_time() + kStepTimeout;
	while (atomic_get(counter) == 0) {
		if (system_time() > end)
			return false;
		snooze(5000);
	}
	return true;
}


class TestWindow : public BDirectWindow {
public:
	TestWindow(fault what)
		:
		BDirectWindow(BRect(100, 100, 163, 163), "lost server",
			B_TITLED_WINDOW, B_NOT_RESIZABLE | B_AVOID_FOCUS),
		fFault(what)
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		const int32 mode = info->buffer_state & B_DIRECT_MODE_MASK;
		atomic_set(&sLastMode, mode);
		if (mode == B_DIRECT_STOP)
			atomic_add(&sStops, 1);
		if (mode != B_DIRECT_START)
			return;

		if (fFault == kWhileConnecting && atomic_get(&sStarts) == 0) {
			DeleteSemaphores();

			// app_server now deletes its area, too. The window has to get by
			// with its clone, as if app_server was really gone.
			area_info area;
			const bigtime_t end = system_time() + kStepTimeout;
			while (get_area_info(fSourceDirectArea, &area) == B_OK) {
				if (system_time() > end)
					finish(1, "app_server keeps the lost connection");
				snooze(5000);
			}
		}
		atomic_add(&sStarts, 1);
	}

	void DeleteSemaphores()
	{
		_CheckSemaphore(fDisableSem, "direct sem");
		_CheckSemaphore(fDisableSemAck, "direct sem ack");
		delete_sem(fDisableSemAck);
		delete_sem(fDisableSem);
	}

	//!	Waits until libgame's thread waits for app_server.
	void WaitUntilIdle()
	{
		const bigtime_t end = system_time() + kStepTimeout;
		int32 count;
		while (get_sem_count(fDisableSem, &count) != B_OK || count >= 0) {
			if (system_time() > end)
				finish(2, "the window doesn't wait for app_server");
			snooze(5000);
		}
	}

	void LoseBuffer()
	{
		_CheckSemaphore(fDisableSem, "direct sem");
		fBufferDesc->bits_area = -1;
		fBufferDesc->bits = NULL;
		release_sem(fDisableSem);
	}

private:
	void _CheckSemaphore(sem_id sem, const char* name)
	{
		sem_info info;
		if (get_sem_info(sem, &info) != B_OK || info.team != sServer
			|| strcmp(info.name, name) != 0) {
			finish(2, "the window's semaphores are not those of app_server");
		}
	}

private:
	fault	fFault;
};


static bool
test_fault(fault what)
{
	atomic_set(&sStarts, 0);
	atomic_set(&sStops, 0);
	atomic_set(&sLastMode, -1);

	TestWindow* window = new TestWindow(what);
	window->Show();
	const thread_id thread = window->Thread();
	if (!wait_for_count(&sStarts))
		finish(2, "no direct connection, app_server may not support it here");

	if (what == kWhileStopped) {
		window->Lock();
		window->Hide();
		window->Unlock();
		if (!wait_for_count(&sStops))
			finish(2, "app_server doesn't stop a hidden window");
	}
	if (what != kWhileConnecting) {
		window->WaitUntilIdle();
		if (what == kNoBuffer)
			window->LoseBuffer();
		window->DeleteSemaphores();
	}

	wait_for_count(&sStops);
	// time for one STOP too many
	snooze(200000);
	const int32 stops = atomic_get(&sStops);
	const bool stopped = stops == 1 && atomic_get(&sLastMode) == B_DIRECT_STOP;

	window->PostMessage(B_QUIT_REQUESTED);
	const bigtime_t end = system_time() + kStepTimeout;
	thread_info info;
	bool closed;
	while (!(closed = get_thread_info(thread, &info) != B_OK)
		&& system_time() < end) {
		snooze(5000);
	}

	const bool passed = stopped && closed && atomic_get(&sStops) == stops;
	printf("%s: %s: B_DIRECT_STOP %d times, the window %s\n",
		passed ? "PASS" : "FAIL", kFaultNames[what], (int)atomic_get(&sStops),
		closed ? "closes" : "hangs when closed");
	fflush(stdout);
	return passed;
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(2, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DirectWindowLostServer", &status);
	if (status != B_OK)
		finish(2, "cannot connect to app_server");
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}

	int32 cookie = 0;
	image_info image;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
		if (strstr(image.name, "libgame.so") != NULL)
			printf("testing %s\n", image.name);
	}

	bool passed = true;
	for (int32 i = 0; i < kFaultCount; i++)
		passed &= test_fault((fault)i);

	finish(passed ? 0 : 1, "direct windows that lose app_server");
	return 0;
}
