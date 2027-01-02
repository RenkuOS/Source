/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file screen_observer_frames_test.cpp
	\brief Tests that a screen observer hears of every frame.

	A remote desktop server only copies what app_server reports as changed. One
	observer takes the whole screen once; then a window changes its color again
	and again, and each time a later read of the same observer must report the
	window, and copy its new color.

	While app_server flips between two pages, frames take another way to the
	screen. On machines where it doesn't, the test passes with any app_server.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <Region.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static const BRect kFrame(100, 100, 163, 163);
static const int32 kChanges = 20;
// A frame takes 17 ms or so, the rest is for a slow machine under load.
static const bigtime_t kFrameTimeout = 2 * 1000000LL;
static const bigtime_t kTimeout = 40 * 1000000LL;

static team_id sServer = -1;
static int32 sFinished;

// The observer's copy of the screen
static area_id sScreenArea = -1;
static uint8* sScreenBits;
static int32 sBytesPerRow;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	static const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: ", kResults[result]);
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
		if (sServer < 0)
			continue;
		// By default, debug_server doesn't kill a crashed app_server, but
		// keeps it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(kFailed, "app_server is gone");
		if (info.debugger_nub_thread >= 0)
			finish(kFailed, "app_server is in the debugger");
	}
	finish(sServer >= 0 ? kFailed : kCannotRun, "not done in time");
	return B_OK;
}


//!	Prints what app_server last wrote to the syslog about flipping.
static void
print_flipping()
{
	const char* state = "unknown, not in the syslog";
	if (FILE* file = fopen("/boot/system/var/log/syslog", "r")) {
		char line[512];
		while (fgets(line, sizeof(line), file) != NULL) {
			if (strstr(line, "app_server: flipping between two pages") != NULL)
				state = "yes";
			else if (strstr(line, "app_server: no second page") != NULL)
				state = "no, an unfixed app_server passes as well";
		}
		fclose(file);
	}
	printf("page flipping: %s\n", state);
}


static void
send_request(uint32 code)
{
	BPrivate::AppServerLink link;
	link.StartMessage(code);
	status_t status = B_ERROR;
	status_t error = link.FlushWithReply(status);
	if (error != B_OK || status != B_OK)
		finish(kCannotRun, "no screen observer");
}


/*!	Lets the observer copy what has changed since its last read, and adds that
	to \a changed.
*/
static void
read_changes(BRegion& changed)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_SCREEN_OBSERVER_READ);
	link.Attach<area_id>(sScreenArea);
	link.Attach<int32>(sBytesPerRow);
	status_t status = B_ERROR;
	status_t error = link.FlushWithReply(status);
	if (error != B_OK || status != B_OK) {
		finish(kCannotRun, "cannot read the screen: %s",
			strerror(error != B_OK ? error : status));
	}

	// width, height, cursor generation, and the number of rectangles
	int32 header[4];
	error = link.Read(header, sizeof(header));
	for (int32 i = 0; error == B_OK && i < header[3]; i++) {
		clipping_rect rect;
		error = link.Read<clipping_rect>(&rect);
		if (error == B_OK)
			changed.Include(rect);
	}
	if (error != B_OK)
		finish(kFailed, "incomplete reply");
}


//!	Returns the color of the window in the observer's copy, in the middle.
static uint32
copied_color()
{
	const uint8* row = sScreenBits
		+ (size_t)((int32)(kFrame.top + kFrame.bottom) / 2) * sBytesPerRow;
	return ((const uint32*)row)[(int32)(kFrame.left + kFrame.right) / 2]
		& 0xffffff;
}


int
main()
{
	if (resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
			NULL)) != B_OK) {
		finish(kCannotRun, "cannot start the watchdog");
	}

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ScreenObserverFrames", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	sServer = BPrivate::AppServerLink().TargetTeam();
	print_flipping();

	const BRect screenFrame = BScreen().Frame();
	sBytesPerRow = (screenFrame.IntegerWidth() + 1) * 4;
	size_t size = (size_t)sBytesPerRow * (screenFrame.IntegerHeight() + 1);
	sScreenArea = create_area("screen copy", (void**)&sScreenBits,
		B_ANY_ADDRESS, (size + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1),
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (sScreenArea < 0)
		finish(kCannotRun, "no memory for a copy of the screen");

	uint32 color = 0x102030;
	BWindow* window = new BWindow(kFrame, "observed", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS);
	BView* view = new BView(window->Bounds(), "color", B_FOLLOW_NONE,
		B_WILL_DRAW);
	view->SetViewColor(color >> 16, (color >> 8) & 0xff, color & 0xff);
	window->AddChild(view);
	window->Show();
	snooze(1000000);

	// The first read copies the whole screen.
	BRegion changed;
	send_request(AS_SCREEN_OBSERVER_START);
	read_changes(changed);
	if (copied_color() != color) {
		finish(kCannotRun, "the window can't be seen: it is covered, or the "
			"display is off");
	}

	for (int32 i = 0; i < kChanges; i++) {
		color = (color + 0x070503) & 0xffffff;
		if (!view->LockLooper())
			finish(kCannotRun, "the window is gone");
		view->SetViewColor(color >> 16, (color >> 8) & 0xff, color & 0xff);
		view->Invalidate();
		window->Flush();
		view->UnlockLooper();

		changed.MakeEmpty();
		const bigtime_t end = system_time() + kFrameTimeout;
		while (true) {
			read_changes(changed);
			BRegion missing(kFrame);
			missing.Exclude(&changed);
			if (missing.CountRects() == 0 && copied_color() == color)
				break;
			if (system_time() > end) {
				finish(kFailed, "change %d of %d: the window was %s, its color "
					"is %06x instead of %06x", (int)i + 1, (int)kChanges,
					missing.CountRects() == 0 ? "reported" : "not reported",
					(unsigned)copied_color(), (unsigned)color);
			}
			snooze(5000);
		}
	}
	send_request(AS_SCREEN_OBSERVER_STOP);
	if (window->Lock())
		window->Quit();
	finish(kPassed, "%d changes reported and copied", (int)kChanges);
	return kPassed;
}
