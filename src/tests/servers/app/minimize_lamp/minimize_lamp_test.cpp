/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	\file minimize_lamp_test.cpp
	\brief A window that is minimized on another workspace must not pour into
	the Deskbar on the current one.

	That could happen while an application keeps window previews, as windows
	on other workspaces have a buffer then.

	Needs the composited desktop. Turns its lamp effect on for about three
	seconds, and switches to another workspace and back.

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

#include <AppServerLink.h>
#include <ServerProtocol.h>
#include <WindowInfo.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static const bigtime_t kSettleTime = 700000;
	// longer than the effect takes

static int32 sHome;
static bool sHadLamp;


static bool
lamp_effect()
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_GET_COMPOSITED_LAMP_EFFECT);
	int32 status;
	bool lamp = false;
	if (link.FlushWithReply(status) == B_OK && status == B_OK)
		link.Read<bool>(&lamp);
	return lamp;
}


static void
set_lamp_effect(bool lamp)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_SET_COMPOSITED_LAMP_EFFECT);
	link.Attach<bool>(lamp);
	link.Flush();
}


static void
restore_desktop()
{
	set_lamp_effect(sHadLamp);
	activate_workspace(sHome);
}


static status_t
watchdog(void*)
{
	snooze(20000000);
	printf("FAIL: the test takes too long\n");
	fflush(stdout);
	restore_desktop();
	_exit(kFailed);
	return B_OK;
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
	return false;
}


/*!	How many pixels in \a frame have the color of the test window, or -1.
*/
static int32
count_pixels(BRect frame)
{
	BBitmap bitmap(frame.OffsetToCopy(B_ORIGIN), B_RGB32);
	if (BScreen().ReadBitmap(&bitmap, false, &frame) != B_OK)
		return -1;

	int32 count = 0;
	const uint8* bits = (const uint8*)bitmap.Bits();
	for (int32 i = 0; i < (int32)bitmap.BitsLength(); i += 4) {
		if (bits[i] > 240 && bits[i + 1] < 15 && bits[i + 2] > 240)
			count++;
	}
	return count;
}


/*!	Minimizes a window of the home workspace while \a workspace is active.
	Returns the most pixels of it seen on the screen once it was hidden, or -1
	if that can't be told.
*/
static int32
minimize_window(int32 workspace)
{
	const BRect frame(40, 60, 279, 239);

	if (!go_to_workspace(sHome))
		return -1;

	BWindow* window = new BWindow(frame, "minimized", B_TITLED_WINDOW, 0,
		1UL << sHome);
	BView* view = new BView(window->Bounds(), "color", B_FOLLOW_ALL,
		B_WILL_DRAW);
	view->SetViewColor(255, 0, 255);
	window->AddChild(view);
	window->Show();
	window->Sync();
	snooze(kSettleTime);

	int32 most = -1;
	if (count_pixels(frame) > 0 && go_to_workspace(workspace)
		&& (workspace == sHome || count_pixels(frame) == 0)) {
		window->Minimize(true);
		window->Sync();

		const bigtime_t end = system_time() + 400000;
		do {
			most = max_c(most, count_pixels(frame));
			snooze(10000);
		} while (system_time() < end);
	}

	window->Lock();
	window->Quit();
	return most;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-minimize-lamp-test");

	if (count_workspaces() < 2) {
		printf("SKIP: there is only one workspace\n");
		return kCannotRun;
	}
	sHome = current_workspace();
	const int32 other = (sHome + 1) % count_workspaces();

	display_mode homeMode;
	display_mode otherMode;
	BScreen screen;
	// A workspace without a mode of its own returns an error, and keeps ours.
	if (screen.GetMode(sHome, &homeMode) != B_OK
		|| (screen.GetMode(other, &otherMode) == B_OK
			&& memcmp(&homeMode, &otherMode, sizeof(display_mode)) != 0)) {
		printf("SKIP: the workspaces have different screen modes\n");
		return kCannotRun;
	}

	BBitmap preview(BRect(0, 0, 7, 7), B_RGB32);
	if (BPrivate::get_window_preview(-1, &preview, 0, NULL)
			== B_NOT_SUPPORTED) {
		printf("SKIP: the desktop isn't composited\n");
		return kCannotRun;
	}

	sHadLamp = lamp_effect();
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	set_lamp_effect(true);
	BPrivate::keep_window_previews(true);
		// app_server takes this back when the test ends

	// Without the effect here, not seeing it there means nothing.
	const int32 current = minimize_window(sHome);
	const int32 elsewhere = current > 0 ? minimize_window(other) : -1;

	restore_desktop();

	printf("pixels seen while minimizing: %" B_PRId32 " on the current "
		"workspace, %" B_PRId32 " from another one\n", current, elsewhere);
	if (current <= 0 || elsewhere < 0) {
		printf("SKIP: the effect can't be seen\n");
		return kCannotRun;
	}
	if (elsewhere > 0) {
		printf("FAIL: the window of another workspace was shown\n");
		return kFailed;
	}
	printf("PASS: the window of another workspace was not shown\n");
	return kPassed;
}
