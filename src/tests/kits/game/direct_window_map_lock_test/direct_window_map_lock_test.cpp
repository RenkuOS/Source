/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_map_lock_test.cpp
	\brief Tests that a direct window connects while the program is busy.

	When app_server shows a direct window, it holds its window lock and waits
	up to half a second for libgame to map the buffer. Until that is done, it
	can't answer requests that need the window lock. This test makes such
	requests from another thread until the window is connected: libgame must not
	wait for them. Otherwise, all windows stall, and app_server drops the direct
	connection.

	A small window appears several times for a moment. If the test fails, the
	desktop stalls for half a second each time.

	To test a libgame.so that isn't installed, put its directory first in
	LIBRARY_PATH; the test prints which one it uses.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <DirectWindow.h>
#include <OS.h>
#include <image.h>

#include <WindowInfo.h>


static const int kRounds = 6;
static const bigtime_t kStepTimeout = 3 * 1000000LL;
static const bigtime_t kMaxRequestTime = 400000;
	// app_server gives up after 500 ms

static int sFailures;

// These outlive the window.
static int32 sStarts;
static int32 sLastMode;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 50 s\n";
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


class TestWindow : public BDirectWindow {
public:
	TestWindow()
		:
		BDirectWindow(BRect(150, 150, 213, 213), "direct map lock",
			B_TITLED_WINDOW, B_AVOID_FOCUS)
	{
		atomic_set(&sStarts, 0);
		atomic_set(&sLastMode, -1);
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		const int32 mode = info->buffer_state & B_DIRECT_MODE_MASK;
		atomic_set(&sLastMode, mode);
		if (mode == B_DIRECT_START)
			atomic_add(&sStarts, 1);
	}
};


static bool
wait_for_starts(int32 count)
{
	const bigtime_t end = system_time() + kStepTimeout;
	while (atomic_get(&sStarts) < count) {
		if (system_time() > end)
			return false;
		snooze(5000);
	}
	return true;
}


static void
close_window(BWindow* window)
{
	if (window->Lock())
		window->Quit();
}


static void
request_window_list()
{
	int32 count;
	free(get_token_list(getpid(), &count));
}


static void
request_new_window()
{
	// It is never shown.
	close_window(new BWindow(BRect(0, 0, 9, 9), "other", B_TITLED_WINDOW, 0));
}


static void
test_requests(const char* name, void (*request)())
{
	int unconnected = 0;
	int lost = 0;
	bigtime_t longest = 0;

	for (int i = 0; i < kRounds; i++) {
		TestWindow* window = new TestWindow;
		const bigtime_t end = system_time() + kStepTimeout;
		window->Show();
		bigtime_t now = system_time();
		while (atomic_get(&sStarts) == 0 && now < end) {
			const bigtime_t start = now;
			request();
			now = system_time();
			if (now - start > longest)
				longest = now - start;
		}

		if (!wait_for_starts(1))
			unconnected++;
		else {
			// time for app_server to drop the connection
			snooze(100000);
			// Moving a window stops and starts the direct access.
			const int32 starts = atomic_get(&sStarts);
			window->MoveBy(20, 0);
			if (!wait_for_starts(starts + 1)
				|| atomic_get(&sLastMode) == B_DIRECT_STOP) {
				lost++;
			}
		}
		close_window(window);
	}

	const bool passed = unconnected == 0 && lost == 0
		&& longest < kMaxRequestTime;
	printf("%s: %s: %d of %d windows not connected, %d lost the connection, "
		"longest request %d ms\n", passed ? "PASS" : "FAIL", name, unconnected,
		kRounds, lost, (int)(longest / 1000));
	fflush(stdout);
	if (!passed)
		sFailures++;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(50);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DirectWindowMapLock", &status);
	if (status != B_OK)
		skip("cannot connect to app_server");

	int32 cookie = 0;
	image_info image;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
		if (strstr(image.name, "libgame.so") != NULL)
			printf("testing %s\n", image.name);
	}

	TestWindow* window = new TestWindow;
	window->Show();
	if (!wait_for_starts(1))
		skip("no direct connection, app_server may not support it here");
	close_window(window);

	test_requests("asking for the window list", request_window_list);
	test_requests("opening another window", request_new_window);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
