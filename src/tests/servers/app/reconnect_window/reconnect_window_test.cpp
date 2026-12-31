/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_window_test.cpp
	\brief Tests that a window outlasts a restart of app_server as it was.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone. It then drops the connection and connects again, and so
	does the window.

	The window is on the last of the 32 workspaces app_server knows, which
	normally doesn't exist, so it can't be seen. Without the fix, it shows up
	on the current workspace for a moment. Being minimized needs the app_server
	to be tested, the rest only libbe.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <Application.h>
#include <Message.h>
#include <OS.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>
#include <WindowInfo.h>

// for BWindow::fLink and the zoom limits
#define private public
#include <Window.h>
#undef private


static const uint32 kWorkspaces = 1UL << 31;

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
report(const char* name, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


//!	Connects this program and \a window to app_server again.
static void
reconnect(BWindow* window)
{
	if (!window->Lock())
		cannot_run("cannot lock the window");
	window->fLink->SetTargetTeam(-1);
	window->Unlock();

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");

	// The window reconnects in its own thread, and is locked meanwhile.
	for (int i = 0; i < 100; i++) {
		if (!window->Lock())
			cannot_run("cannot lock the window");
		const bool connected = window->fLink->TargetTeam() >= 0;
		window->Unlock();
		if (connected)
			return;
		snooze(50000);
	}
	cannot_run("the window did not connect again");
}


static bool
has_limits(BWindow* window)
{
	float minWidth, maxWidth, minHeight, maxHeight;
	window->GetSizeLimits(&minWidth, &maxWidth, &minHeight, &maxHeight);
	return minWidth == 150 && maxWidth == 400 && minHeight == 120
		&& maxHeight == 300;
}


//!	Whether app_server has minimized the only window of this program.
static bool
is_minimized(BWindow* window)
{
	window->Workspaces();
		// waits until app_server has handled all messages of the window

	// The one from before the reconnect may not be gone yet.
	for (int i = 0; i < 100; i++) {
		int32 count = 0;
		int32* tokens = get_token_list(be_app->Team(), &count);
		client_window_info* info
			= count == 1 ? get_window_info(tokens[0]) : NULL;
		free(tokens);
		if (info != NULL) {
			const bool minimized = info->is_mini;
			free(info);
			return minimized;
		}
		snooze(50000);
	}
	cannot_run("app_server does not know exactly one window");
	return false;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ReconnectWindowTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	BWindow* window = new BWindow(BRect(100, 100, 299, 249), "reconnect",
		B_TITLED_WINDOW, B_AVOID_FOCUS | B_AVOID_FRONT, kWorkspaces);
	window->SetSizeLimits(150, 400, 120, 300);
	window->SetZoomLimits(350, 250);
	window->Show();
	const BRect frame = window->Frame();
	if (window->Workspaces() != kWorkspaces || !has_limits(window))
		cannot_run("cannot set up the window");

	reconnect(window);
	report("workspaces given to the constructor",
		window->Workspaces() == kWorkspaces);
	report("size limits", has_limits(window));
	report("zoom limits", window->fMaxZoomWidth == 350
		&& window->fMaxZoomHeight == 250);
	report("frame", window->Frame() == frame);
	report("not minimized", !is_minimized(window));

	const uint32 workspaces = kWorkspaces | (kWorkspaces >> 1);
	window->SetWorkspaces(workspaces);
	if (window->Workspaces() != workspaces)
		cannot_run("cannot change the workspaces");
	window->Minimize(true);
	if (!is_minimized(window))
		cannot_run("cannot minimize the window");

	reconnect(window);
	report("workspaces set later", window->Workspaces() == workspaces);
	report("minimized", window->IsMinimized() && is_minimized(window));
	report("size limits after another restart", has_limits(window));

	if (window->Lock())
		window->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
