/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	\file workspaces_view_test.cpp
	\brief A workspaces view must follow the windows on the desktop, also when
	its window was shown while another workspace was active.

	Opens another window, and compares what the workspaces view shows on the
	screen with what it shows once it was told to draw itself again.

	Switches to another workspace and back a few times, which takes about ten
	seconds. Don't move windows meanwhile.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <ViewPrivate.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static const bigtime_t kSettleTime = 400000;

static int32 sHome;
static int32 sOther;
static int sFailures;
static bool sCannotRun;


/*!	Goes back to the workspace the user was on if app_server doesn't answer.
*/
static status_t
watchdog(void*)
{
	snooze(40000000);
	printf("FAIL: the test takes too long\n");
	fflush(stdout);
	activate_workspace(sHome);
	_exit(kFailed);
	return B_OK;
}


static void
cannot_run(const char* reason)
{
	printf("SKIP: %s\n", reason);
	sCannotRun = true;
}


static bool
go_to_workspace(int32 workspace)
{
	activate_workspace(workspace);
	for (int32 i = 0; i < 60; i++) {
		if (current_workspace() == workspace) {
			snooze(kSettleTime);
			return true;
		}
		snooze(50000);
	}
	cannot_run("the workspace can't be switched");
	return false;
}


static bool
read_screen(BBitmap& bitmap, BRect frame)
{
	snooze(kSettleTime);
	return BScreen().ReadBitmap(&bitmap, false, &frame) == B_OK;
}


static bool
same_picture(const BBitmap& a, const BBitmap& b)
{
	const uint32* bitsA = (const uint32*)a.Bits();
	const uint32* bitsB = (const uint32*)b.Bits();
	for (int32 i = 0; i < (int32)a.BitsLength() / 4; i++) {
		// The fourth byte means nothing in B_RGB32
		if (((bitsA[i] ^ bitsB[i]) & B_HOST_TO_LENDIAN_INT32(0xffffff)) != 0)
			return false;
	}
	return true;
}


/*!	Shows a window with a workspaces view while \a showOn is active, and
	checks that the view notices another window on the home workspace.
*/
static void
test(const char* name, int32 showOn, bool hideFirst)
{
	const BRect frame(40, 60, 279, 239);
	const uint32 workspaces = 1UL << sHome;

	if (sCannotRun || !go_to_workspace(showOn))
		return;

	BWindow* window = new BWindow(frame, "workspaces view", B_TITLED_WINDOW, 0,
		workspaces);
	BView* view = new BView(window->Bounds(), "workspaces", B_FOLLOW_ALL,
		B_WILL_DRAW | kWorkspacesViewFlag);
	window->AddChild(view);
	window->Show();
	window->Sync();
	if (hideFirst) {
		window->Hide();
		window->Sync();
		window->Show();
		window->Sync();
	}

	if (go_to_workspace(sHome)) {
		window->Activate();
		window->Sync();

		BBitmap before(window->Bounds(), B_RGB32);
		BBitmap after(window->Bounds(), B_RGB32);
		BBitmap redrawn(window->Bounds(), B_RGB32);
		bool read = read_screen(before, frame);

		// It doesn't cover the other one, and leaves the focus alone.
		BWindow* other = new BWindow(BRect(40, 290, 339, 409), "other",
			B_TITLED_WINDOW, B_AVOID_FOCUS, workspaces);
		other->Show();
		other->Sync();
		read = read_screen(after, frame) && read;

		if (window->Lock()) {
			view->Invalidate();
			window->Unlock();
		}
		window->Sync();
		read = read_screen(redrawn, frame) && read;

		if (!read)
			cannot_run("the screen can't be read");
		else if (same_picture(before, redrawn))
			cannot_run("the other window can't be seen in the view");
		else {
			bool ok = same_picture(after, redrawn);
			printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
			if (!ok)
				sFailures++;
		}
		fflush(stdout);

		other->Lock();
		other->Quit();
	}

	window->Lock();
	window->Quit();
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-workspaces-view-test");

	if (count_workspaces() < 2) {
		printf("SKIP: there is only one workspace\n");
		return kCannotRun;
	}
	sHome = current_workspace();
	sOther = (sHome + 1) % count_workspaces();

	display_mode homeMode;
	display_mode otherMode;
	BScreen screen;
	// A workspace without a mode of its own returns an error, and keeps ours.
	if (screen.GetMode(sHome, &homeMode) != B_OK
		|| (screen.GetMode(sOther, &otherMode) == B_OK
			&& memcmp(&homeMode, &otherMode, sizeof(display_mode)) != 0)) {
		printf("SKIP: the workspaces have different screen modes\n");
		return kCannotRun;
	}

	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	test("shown on the current workspace", sHome, false);
	test("hidden and shown on the current workspace", sHome, true);
	test("shown on another workspace", sOther, false);
	test("hidden and shown on another workspace", sOther, true);

	activate_workspace(sHome);

	if (sFailures > 0) {
		printf("%d FAILED\n", sFailures);
		return kFailed;
	}
	if (sCannotRun)
		return kCannotRun;
	printf("all passed\n");
	return kPassed;
}
