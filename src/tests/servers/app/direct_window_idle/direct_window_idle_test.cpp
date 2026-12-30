/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_idle_test.cpp
	\brief Tests that a direct window that can't be seen costs no time.

	The compositor puts the contents of a connected BDirectWindow on the screen
	in every frame. While the window is below the screen, or while an
	application owns the screen like a BWindowScreen does, there is nothing to
	show, and the compositor's thread must not use the processor. Afterwards,
	what is written to the window's buffer must reach the screen again.

	Only with a driver that has a vertical retrace could the thread run without
	a pause. On other machines the test passes with any app_server.

	The screen is read as a screen observer does. BScreen::ReadBitmap() makes
	app_server draw a frame first, which would hide a compositor that is stuck.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Autolock.h>
#include <DirectWindow.h>
#include <Locker.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const float kLeft = 100;
static const float kTop = 100;
static const int32 kSize = 64;

// In percent of one processor. An unfixed app_server uses nearly all of it.
static const int32 kMaxLoad = 25;
static const int32 kColors = 20;
// A frame takes 17 ms or so, the rest is for a slow machine under load.
static const bigtime_t kFrameTimeout = 2 * 1000000LL;
static const bigtime_t kConnectTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 55 * 1000000LL;

static team_id sServer = -1;
static thread_id sCompositor = -1;
static int32 sFinished;
static bool sFailed;

// A copy of the screen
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
check(bool ok, const char* what, int value)
{
	printf("%s: %s: %d\n", ok ? "ok" : "WRONG", what, value);
	if (!ok)
		sFailed = true;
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
	finish(sServer >= 0 ? kFailed : kCannotRun, "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


class DirectWindow : public BDirectWindow {
public:
	DirectWindow()
		:
		BDirectWindow(BRect(kLeft, kTop, kLeft + kSize - 1, kTop + kSize - 1),
			"direct idle", B_NO_BORDER_WINDOW_LOOK,
			B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS),
		fBufferLock("buffer"),
		fBits(NULL),
		fConnected(false),
		fClipCount(0)
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		// app_server waits for this, and the buffer isn't used after a stop.
		BAutolock _(fBufferLock);
		fConnected = (info->buffer_state & B_DIRECT_MODE_MASK)
			!= B_DIRECT_STOP;
		if (!fConnected)
			return;

		fClipCount = info->clip_list_count;
		fClip = info->clip_bounds;
		fBits = info->bits_per_pixel == 32 ? (uint8*)info->bits : NULL;
		fBytesPerRow = info->bytes_per_row;
	}

	//!	Waits until the window is connected, with something to draw to or not.
	void WaitForConnection(bool clipping)
	{
		const bigtime_t end = system_time() + kConnectTimeout;
		while (system_time() < end) {
			{
				BAutolock _(fBufferLock);
				if (fConnected && (fClipCount > 0) == clipping)
					return;
			}
			snooze(5000);
		}
		finish(kCannotRun, clipping ? "the window isn't connected"
			: "the window isn't connected below the screen");
	}

	void Fill(uint32 color)
	{
		BAutolock _(fBufferLock);
		if (!fConnected || fClipCount == 0 || fBits == NULL)
			return;
		for (int32 y = fClip.top; y <= fClip.bottom; y++) {
			uint32* row = (uint32*)(fBits + (size_t)y * fBytesPerRow);
			for (int32 x = fClip.left; x <= fClip.right; x++)
				row[x] = color;
		}
	}

	void PrintState()
	{
		BAutolock _(fBufferLock);
		printf("%s, %d clipping rects\n", fConnected ? "connected"
			: "not connected", (int)fClipCount);
	}

private:
	BLocker			fBufferLock;
	uint8*			fBits;
	int32			fBytesPerRow;
	clipping_rect	fClip;
	bool			fConnected;
	int32			fClipCount;
};


/*!	Draws again as soon as it has drawn: app_server puts off each update until
	the compositor has shown the one before in a frame.
*/
class BusyView : public BView {
public:
	BusyView(BRect frame)
		:
		BView(frame, "busy", B_FOLLOW_NONE, B_WILL_DRAW),
		fDrawn(0)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		atomic_add(&fDrawn, 1);
		Invalidate();
	}

	int32 CountDrawn() { return atomic_get(&fDrawn); }

private:
	int32	fDrawn;
};


static thread_id
find_compositor()
{
	int32 cookie = 0;
	thread_info info;
	while (get_next_thread_info(sServer, &cookie, &info) == B_OK) {
		if (strcmp(info.name, "compositor") == 0)
			return info.thread;
	}
	return -1;
}


/*!	Returns how busy the compositor is, in percent of one processor: the lowest
	of a few intervals, as something else on the screen may be moving.
*/
static int32
compositor_load(bigtime_t interval)
{
	int32 lowest = 1000;
	for (int32 i = 0; i < 3; i++) {
		thread_info before;
		thread_info after;
		const bigtime_t start = system_time();
		status_t status = get_thread_info(sCompositor, &before);
		snooze(interval);
		if (status != B_OK || get_thread_info(sCompositor, &after) != B_OK)
			return 1000;
		const bigtime_t used = after.user_time - before.user_time
			+ after.kernel_time - before.kernel_time;
		lowest = min_c(lowest, (int32)(used * 100 / (system_time() - start)));
	}
	return lowest;
}


//!	Sends a request, with an argument that only some of them read.
static status_t
send_request(uint32 code, bool argument = false)
{
	BPrivate::AppServerLink link;
	link.StartMessage(code);
	link.Attach<bool>(argument);
	status_t status = B_ERROR;
	status_t error = link.FlushWithReply(status);
	return error != B_OK ? error : status;
}


/*!	Returns the pixel in the middle of the window. A new observer gets the
	whole screen, whatever has been reported as changed.
*/
static uint32
read_pixel()
{
	status_t status = send_request(AS_SCREEN_OBSERVER_START);
	if (status == B_OK) {
		BPrivate::AppServerLink link;
		link.StartMessage(AS_SCREEN_OBSERVER_READ);
		link.Attach<area_id>(sScreenArea);
		link.Attach<int32>(sBytesPerRow);
		status_t error = link.FlushWithReply(status);
		if (error != B_OK)
			status = error;
	}
	send_request(AS_SCREEN_OBSERVER_STOP);
	if (status != B_OK)
		finish(kCannotRun, "cannot read the screen: %s", strerror(status));

	const uint8* row = sScreenBits
		+ (size_t)((int32)kTop + kSize / 2) * sBytesPerRow;
	return ((const uint32*)row)[(int32)kLeft + kSize / 2] & 0xffffff;
}


/*!	Writes one color after the other to the window's buffer, and checks that
	they get to the screen. Nothing else asks for a frame. Each is written
	until it is there: app_server may still clear the window.
*/
static bool
check_colors(DirectWindow* window, const char* what)
{
	static uint32 color = 0x102030;
	for (int32 i = 0; i < kColors; i++) {
		color = (color + 0x070503) & 0xffffff;
		const bigtime_t end = system_time() + kFrameTimeout;
		uint32 pixel;
		do {
			window->Fill(0xff000000 | color);
			snooze(5000);
			pixel = read_pixel();
			if (pixel != color && system_time() > end) {
				printf("WRONG: colors shown, %s: %d of %d, wanted %06x, read "
					"%06x, ", what, (int)i, (int)kColors, (unsigned)color,
					(unsigned)pixel);
				window->PrintState();
				return false;
			}
		} while (pixel != color);
	}
	printf("ok: colors shown, %s: %d\n", what, (int)kColors);
	return true;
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
	BApplication app("application/x-vnd.Renku-DirectWindowIdle", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	sCompositor = find_compositor();
	if (sCompositor < 0)
		finish(kCannotRun, "the desktop isn't composited");

	BRect screenFrame;
	{
		BScreen screen;
		screenFrame = screen.Frame();
		status = screen.WaitForRetrace(100000);
	}
	printf("vertical retrace: %s\n", status == B_OK || status == B_TIMED_OUT
		? "yes" : "no, an unfixed app_server passes as well");

	sBytesPerRow = (screenFrame.IntegerWidth() + 1) * 4;
	size_t size = (size_t)sBytesPerRow * (screenFrame.IntegerHeight() + 1);
	sScreenArea = create_area("screen copy", (void**)&sScreenBits,
		B_ANY_ADDRESS, (size + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1),
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (sScreenArea < 0)
		finish(kCannotRun, "no memory for a copy of the screen");

	DirectWindow* window = new DirectWindow;
	window->Show();
	window->WaitForConnection(true);
	if (!check_colors(window, "at the start")) {
		finish(kCannotRun, "the window can't be seen: it is covered, or the "
			"display is off");
	}

	window->MoveTo(kLeft, screenFrame.bottom + 100);
	window->WaitForConnection(false);
	snooze(300000);
	int32 load = compositor_load(700000);
	check(load <= kMaxLoad, "compositor load in %, window below the screen",
		load);

	BWindow* busyWindow = new BWindow(BRect(kLeft + 100, kTop, kLeft + 131,
		kTop + 31), "busy", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS);
	BusyView* busyView = new BusyView(busyWindow->Bounds());
	busyWindow->AddChild(busyView);
	busyWindow->Show();
	snooze(300000);
	int32 drawn = busyView->CountDrawn();
	snooze(1000000);
	drawn = busyView->CountDrawn() - drawn;
	check(drawn >= 10, "draws/s of another window waiting for frames", drawn);
	if (busyWindow->Lock())
		busyWindow->Quit();

	window->MoveTo(kLeft, kTop);
	window->WaitForConnection(true);
	if (!check_colors(window, "window back on screen"))
		sFailed = true;

	// Nothing may end the test before the screen is given back.
	status = send_request(AS_DIRECT_SCREEN_LOCK, true);
	if (status != B_OK)
		finish(kCannotRun, "cannot lock the screen: %s", strerror(status));
	load = compositor_load(400000);
	status = send_request(AS_DIRECT_SCREEN_LOCK, false);
	if (status != B_OK)
		finish(kFailed, "cannot unlock the screen: %s", strerror(status));
	check(load <= kMaxLoad, "compositor load in %, screen taken", load);
	if (!check_colors(window, "screen given back"))
		sFailed = true;

	if (window->Lock())
		window->Quit();

	if (sFailed)
		finish(kFailed, "an unseen direct window isn't handled well");
	finish(kPassed, "a direct window that can't be seen costs no time");
	return kPassed;
}
