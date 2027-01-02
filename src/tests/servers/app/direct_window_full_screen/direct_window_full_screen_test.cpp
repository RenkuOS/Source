/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_full_screen_test.cpp
	\brief Tests that direct windows leave full screen as they entered it.

	Covers the screen a few times, for a fraction of a second each. The screen
	mode doesn't change. app_server removes the window when the test ends, in
	whatever way it does.

	Programs can't find out whether the cursor is visible. With "--cursor", the
	test closes a window that is full screen while another one of its windows
	is open, and then waits for 5 s: the cursor must be visible during that.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <Region.h>
#include <Window.h>

#include <WindowInfo.h>
#include <WindowPrivate.h>

// SetFullScreen() ignores what it thinks is no change.
#define private public
#include <DirectWindow.h>
#undef private


static const char* const kTitle = "direct full screen";

static BRect sFrame;
	// of the current window, before full screen
static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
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


//!	What app_server knows about the test's window. The caller must free it.
static client_window_info*
window_info_of_test()
{
	int32 count = 0;
	int32* tokens = get_token_list(getpid(), &count);
	client_window_info* found = NULL;
	for (int32 i = 0; i < count && found == NULL; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info != NULL && strcmp(info->name, kTitle) == 0)
			found = info;
		else
			free(info);
	}
	free(tokens);
	if (found == NULL)
		skip("cannot find the window");
	return found;
}


static BRect
frame_of(const client_window_info* info)
{
	return BRect(info->window_left, info->window_top, info->window_right,
		info->window_bottom);
}


class TestWindow : public BDirectWindow {
public:
	TestWindow(window_feel feel)
		:
		BDirectWindow(BRect(150, 150, 249, 219), kTitle,
			B_TITLED_WINDOW_LOOK, feel, B_AVOID_FOCUS),
		fConnected(0)
	{
		client_window_info* info = window_info_of_test();
		sFrame = frame_of(info);
		free(info);

		// Nothing may ask app_server for window infos until the window is
		// connected: libgame needs the same lock to map the buffer, and
		// app_server drops the direct connection if that takes too long.
		Show();
		for (int i = 0; i < 100 && atomic_get(&fConnected) == 0; i++)
			snooze(50000);
		if (atomic_get(&fConnected) == 0)
			skip("no direct connection, app_server may not support it here");
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		if ((info->buffer_state & B_DIRECT_MODE_MASK) == B_DIRECT_START)
			atomic_set(&fConnected, 1);
	}

	//!	Asks app_server, even if the window is in that state already.
	void ForceFullScreen(bool enable)
	{
		fIsFullScreen = !enable;
		status_t status = SetFullScreen(enable);
		if (status != B_OK) {
			printf("SetFullScreen(): %s\n", strerror(status));
			skip("the window has no direct connection anymore");
		}
	}

private:
	int32	fConnected;
};


static void
check(const char* name, window_feel feel, bool fullScreen)
{
	client_window_info* info = window_info_of_test();
	const BRect frame = frame_of(info);
	const bool passed = info->feel == (uint32)feel
		&& (frame == sFrame) == !fullScreen;
	printf("%s: %s: feel %d, frame (%g, %g, %g, %g)\n",
		passed ? "PASS" : "FAIL", name, (int)info->feel, frame.left,
		frame.top, frame.right, frame.bottom);
	fflush(stdout);
	free(info);
	if (!passed)
		sFailures++;
}


static void
close_window(BWindow* window)
{
	if (window->Lock())
		window->Quit();
}


int
main(int argc, char** argv)
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DirectWindowFullScreen",
		&status);
	if (status != B_OK)
		skip("cannot connect to app_server");

	if (argc > 1 && strcmp(argv[1], "--cursor") == 0) {
		BWindow* other = new BWindow(BRect(300, 300, 499, 399), "cursor?",
			B_TITLED_WINDOW, 0);
		other->Show();
		TestWindow* window = new TestWindow(B_NORMAL_WINDOW_FEEL);
		window->ForceFullScreen(true);
		snooze(1000000);
		close_window(window);
		printf("Is the cursor visible now?\n");
		fflush(stdout);
		snooze(5000000);
		close_window(other);
		return 0;
	}

	TestWindow* window = new TestWindow(B_NORMAL_WINDOW_FEEL);
	window->ForceFullScreen(true);
	check("entering", kWindowScreenFeel, true);
	window->ForceFullScreen(false);
	check("leaving", B_NORMAL_WINDOW_FEEL, false);
	close_window(window);

	window = new TestWindow(B_FLOATING_ALL_WINDOW_FEEL);
	window->ForceFullScreen(true);
	window->ForceFullScreen(false);
	check("leaving, floating window", B_FLOATING_ALL_WINDOW_FEEL, false);
	close_window(window);

	window = new TestWindow(B_NORMAL_WINDOW_FEEL);
	window->ForceFullScreen(true);
	window->ForceFullScreen(true);
	window->ForceFullScreen(false);
	check("leaving after entering twice", B_NORMAL_WINDOW_FEEL, false);
	close_window(window);

	window = new TestWindow(B_NORMAL_WINDOW_FEEL);
	window->ForceFullScreen(false);
	check("leaving without entering", B_NORMAL_WINDOW_FEEL, false);
	close_window(window);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
