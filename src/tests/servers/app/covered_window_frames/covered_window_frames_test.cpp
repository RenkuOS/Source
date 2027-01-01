/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file covered_window_frames_test.cpp
	\brief Tests that what is drawn in a covered window costs no frames.

	A window that draws all the time, and a connected BDirectWindow, are
	measured alone and under an opaque window: the compositor's threads must use
	much less time when nothing can be seen. Both are measured in the same run,
	so the speed of the machine doesn't matter. Meanwhile the window must still
	be told about frames, at the usual rate, and when the cover goes, what was
	drawn last must be on the screen.

	The screen is read as a screen observer does. BScreen::ReadBitmap() makes
	app_server draw a frame first, which would hide one that is missing.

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

// Large enough for its frames to be the most of what the compositor does
static const BRect kFrame(60, 60, 699, 539);
static const BRect kCoverFrame(50, 50, 709, 549);
static const float kCoverShift = 320;
// Where the screen is looked at: the first is uncovered by moving the cover
static const int32 kPointCount = 3;
static const int32 kPointX[kPointCount] = { 100, 400, 660 };
static const int32 kPointY = 300;

static const uint32 kCoverColor = 0x204060;

// Covered against uncovered, in percent: about 100 when covered windows are
// composited, a small part of that when they aren't.
static const int32 kMaxCost = 50;
// Less than this per second is too little to compare.
static const int32 kMinTime = 1000;
// A frame takes 17 ms or so, the rest is for a slow machine under load.
static const bigtime_t kFrameTimeout = 2 * 1000000LL;
static const bigtime_t kTimeout = 55 * 1000000LL;

static team_id sServer = -1;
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


/*!	Fills itself with one color. While busy, it draws again as soon as it has
	drawn: app_server puts off each update until the one before has had a frame.
*/
class ColorView : public BView {
public:
	ColorView(BRect frame, uint32 color)
		:
		BView(frame, "color", B_FOLLOW_NONE, B_WILL_DRAW),
		fColor(color),
		fBusy(true),
		fDrawn(0)
	{
		SetViewColor(B_TRANSPARENT_COLOR);
	}

	virtual void Draw(BRect updateRect)
	{
		SetHighColor(fColor >> 16, (fColor >> 8) & 0xff, fColor & 0xff);
		FillRect(Bounds());
		atomic_add(&fDrawn, 1);
		if (fBusy)
			Invalidate();
	}

	//!	Draws once more, in another color, and waits until that is done.
	void DrawLast(uint32 color)
	{
		if (!LockLooper())
			return;
		fColor = color;
		fBusy = false;
		const int32 drawn = CountDrawn();
		Invalidate();
		UnlockLooper();

		const bigtime_t end = system_time() + kFrameTimeout;
		while (CountDrawn() == drawn && system_time() < end)
			snooze(5000);
		// for the end of the update, and the frame after it
		snooze(200000);
	}

	int32 CountDrawn() { return atomic_get(&fDrawn); }

private:
	uint32	fColor;
	bool	fBusy;
	int32	fDrawn;
};


class DirectWindow : public BDirectWindow {
public:
	DirectWindow()
		:
		BDirectWindow(kFrame, "covered direct", B_NO_BORDER_WINDOW_LOOK,
			B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS),
		fBufferLock("buffer"),
		fBits(NULL)
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		// app_server waits for this, and the buffer isn't used after a stop.
		BAutolock _(fBufferLock);
		fBits = NULL;
		if ((info->buffer_state & B_DIRECT_MODE_MASK) == B_DIRECT_STOP
			|| info->bits_per_pixel != 32 || info->clip_list_count == 0) {
			return;
		}
		fClip = info->clip_bounds;
		fBits = (uint8*)info->bits;
		fBytesPerRow = info->bytes_per_row;
	}

	bool Fill(uint32 color)
	{
		BAutolock _(fBufferLock);
		if (fBits == NULL)
			return false;
		for (int32 y = fClip.top; y <= fClip.bottom; y++) {
			uint32* row = (uint32*)(fBits + (size_t)y * fBytesPerRow);
			for (int32 x = fClip.left; x <= fClip.right; x++)
				row[x] = 0xff000000 | color;
		}
		return true;
	}

private:
	BLocker			fBufferLock;
	uint8*			fBits;
	int32			fBytesPerRow;
	clipping_rect	fClip;
};


static BWindow*
show_window(BRect frame, uint32 flags, rgb_color color)
{
	BWindow* window = new BWindow(frame, "cover", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS | flags);
	BView* view = new BView(window->Bounds(), "cover", B_FOLLOW_NONE,
		B_WILL_DRAW);
	view->SetViewColor(color);
	window->AddChild(view);
	window->Show();
	return window;
}


static BWindow*
show_cover()
{
	return show_window(kCoverFrame, 0, make_color(kCoverColor >> 16,
		(kCoverColor >> 8) & 0xff, kCoverColor & 0xff));
}


static void
close_window(BWindow* window)
{
	if (window->Lock())
		window->Quit();
}


/*!	Returns the time the compositor and its helpers have used, or -1 when there
	is no compositor.
*/
static bigtime_t
compositor_time()
{
	bigtime_t time = -1;
	int32 cookie = 0;
	thread_info info;
	while (get_next_thread_info(sServer, &cookie, &info) == B_OK) {
		if (strncmp(info.name, "compositor", 10) == 0)
			time = max_c(time, 0) + info.user_time + info.kernel_time;
	}
	return time;
}


/*!	Returns how many microseconds the compositor uses per second: the lowest of
	a few intervals, as something else on the screen may be moving.
*/
static int32
measure_compositor()
{
	snooze(300000);
	bigtime_t lowest = 1000000000;
	for (int32 i = 0; i < 3; i++) {
		const bigtime_t start = system_time();
		const bigtime_t before = compositor_time();
		snooze(500000);
		const bigtime_t used = compositor_time() - before;
		lowest = min_c(lowest, used * 1000000 / (system_time() - start));
	}
	return (int32)lowest;
}


//!	Compares what the same frames cost with the window covered and uncovered.
static void
check_cost(const char* what, int32 uncovered, int32 covered)
{
	printf("compositor time, %s: %d us/s uncovered, %d us/s covered\n", what,
		(int)uncovered, (int)covered);
	if (uncovered < kMinTime)
		finish(kCannotRun, "the compositor uses too little time to compare");
	const int32 percent = (int32)((int64)covered * 100 / uncovered);
	check(percent <= kMaxCost, "cost of the covered window in %", percent);
}


static status_t
send_request(uint32 code)
{
	BPrivate::AppServerLink link;
	link.StartMessage(code);
	status_t status = B_ERROR;
	status_t error = link.FlushWithReply(status);
	return error != B_OK ? error : status;
}


/*!	Copies the screen. A new observer gets all of it, whatever has been reported
	as changed.
*/
static void
read_screen()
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
}


/*!	Waits until the screen shows \a first at the first point, and \a others at
	the other ones.
*/
static bool
check_screen(const char* what, uint32 first, uint32 others)
{
	const bigtime_t start = system_time();
	while (true) {
		read_screen();
		const uint32* row = (const uint32*)(sScreenBits
			+ (size_t)kPointY * sBytesPerRow);
		int32 i = 0;
		while (i < kPointCount && (row[kPointX[i]] & 0xffffff)
				== (i == 0 ? first : others)) {
			i++;
		}
		const bigtime_t time = system_time() - start;
		if (i == kPointCount) {
			printf("ok: %s: after %d ms\n", what, (int)(time / 1000));
			return true;
		}
		if (time > kFrameTimeout) {
			printf("WRONG: %s: %06x at %d, %d instead of %06x\n", what,
				(unsigned)(row[kPointX[i]] & 0xffffff), (int)kPointX[i],
				(int)kPointY, (unsigned)(i == 0 ? first : others));
			sFailed = true;
			return false;
		}
		snooze(5000);
	}
}


static void
test_drawing_window()
{
	BWindow* window = new BWindow(kFrame, "covered", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS);
	ColorView* view = new ColorView(window->Bounds(), 0x804020);
	window->AddChild(view);
	window->Show();
	if (!check_screen("window shown", 0x804020, 0x804020)) {
		finish(kCannotRun, "the window can't be seen: it is covered, or the "
			"display is off");
	}

	int32 drawn = view->CountDrawn();
	const int32 uncovered = measure_compositor();
	const int32 uncoveredDrawn = view->CountDrawn() - drawn;

	// The screen may be faster or slower than the 60 Hz a window that can't be
	// seen is drawn at.
	const int32 maxDrawn = max_c(uncoveredDrawn, 60) * 3;
	printf("updates uncovered: %d\n", (int)uncoveredDrawn);

	window->MoveTo(kFrame.left, BScreen().Frame().bottom + 100);
	snooze(300000);
	drawn = view->CountDrawn();
	measure_compositor();
	drawn = view->CountDrawn() - drawn;
	check(drawn >= 10 && drawn <= maxDrawn, "updates below the screen", drawn);
	window->MoveTo(kFrame.LeftTop());

	BWindow* cover = show_cover();
	check_screen("cover shown", kCoverColor, kCoverColor);

	drawn = view->CountDrawn();
	const int32 covered = measure_compositor();
	drawn = view->CountDrawn() - drawn;
	check_cost("drawing window", uncovered, covered);

	check(drawn >= 10 && drawn <= maxDrawn, "updates while covered", drawn);

	view->DrawLast(0x30a050);
	check_screen("drawn while covered", kCoverColor, kCoverColor);
	cover->MoveBy(kCoverShift, 0);
	check_screen("cover moved away from one part", 0x30a050, kCoverColor);
	view->DrawLast(0x5030a0);
	check_screen("drawn while partly covered", 0x5030a0, kCoverColor);
	close_window(cover);
	check_screen("cover closed", 0x5030a0, 0x5030a0);

	// It never draws, and what is behind it shows.
	cover = show_window(kCoverFrame, B_TRANSPARENT_WINDOW,
		B_TRANSPARENT_COLOR);
	snooze(300000);
	view->DrawLast(0xa09030);
	check_screen("drawn behind a transparent window", 0xa09030, 0xa09030);
	close_window(cover);
	close_window(window);
}


static void
test_direct_window()
{
	DirectWindow* window = new DirectWindow;
	window->Show();
	const bigtime_t end = system_time() + 5 * kFrameTimeout;
	while (!window->Fill(0x406080)) {
		if (system_time() > end)
			finish(kCannotRun, "the direct window isn't connected");
		snooze(5000);
	}
	// app_server may still have cleared the window after that.
	snooze(300000);
	window->Fill(0x406080);
	if (!check_screen("direct window shown", 0x406080, 0x406080))
		finish(kCannotRun, "the direct window can't be seen");
	const int32 uncovered = measure_compositor();

	BWindow* cover = show_cover();
	check_screen("cover shown", kCoverColor, kCoverColor);
	const int32 covered = measure_compositor();
	check_cost("direct window", uncovered, covered);

	window->Fill(0x806040);
	snooze(200000);
	check_screen("written while covered", kCoverColor, kCoverColor);
	close_window(cover);
	check_screen("cover closed", 0x806040, 0x806040);
	// Nothing but the frames of the direct window brings this to the screen.
	snooze(200000);
	window->Fill(0x608040);
	check_screen("written afterwards", 0x608040, 0x608040);
	close_window(window);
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
	BApplication app("application/x-vnd.Renku-CoveredWindowFrames", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	if (compositor_time() < 0)
		finish(kCannotRun, "the desktop isn't composited");

	const BRect screenFrame = BScreen().Frame();
	if (!screenFrame.Contains(kCoverFrame))
		finish(kCannotRun, "the screen is too small");

	sBytesPerRow = (screenFrame.IntegerWidth() + 1) * 4;
	size_t size = (size_t)sBytesPerRow * (screenFrame.IntegerHeight() + 1);
	sScreenArea = create_area("screen copy", (void**)&sScreenBits,
		B_ANY_ADDRESS, (size + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1),
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (sScreenArea < 0)
		finish(kCannotRun, "no memory for a copy of the screen");

	test_drawing_window();
	test_direct_window();

	if (sFailed)
		finish(kFailed, "covered windows aren't handled well");
	finish(kPassed, "covered windows cost no frames");
	return kPassed;
}
