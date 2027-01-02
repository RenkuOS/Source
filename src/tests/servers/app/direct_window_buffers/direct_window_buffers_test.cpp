/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_buffers_test.cpp
	\brief Tests that BDirectWindow unmaps its buffer when it is closed.

	Opens and closes a small direct window many times. Each time, it must get a
	buffer it can write to, and the area with that buffer must be gone from this
	team once the window is. Then closes one of two direct windows: without
	compositing both use the same mapping of the frame buffer, which has to stay
	for the other one.

	This is a test of libgame.so. To test one that isn't installed, put its
	directory first in LIBRARY_PATH; the test prints which one it uses.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <DirectWindow.h>
#include <OS.h>
#include <image.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const char* const kSignature
	= "application/x-vnd.Renku-DirectWindowBuffers";

// With compositing, an unfixed libgame keeps a buffer per window. It is as
// large as the screen, but only the pages below the window use memory.
static const int32 kWindows = 25;

// The test takes a few seconds. The rest is for a slow machine under load.
static const bigtime_t kConnectTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 50 * 1000000LL;

static team_id sServer = -1;
static int32 sFinished;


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
check_server()
{
	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(kFailed, "app_server is gone");
	if (info.debugger_nub_thread >= 0)
		finish(kFailed, "app_server is in the debugger");
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		if (sServer >= 0)
			check_server();
	}
	finish(sServer >= 0 ? kFailed : kCannotRun, "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


enum {
	kWaiting,
	kValid,
	kInvalid,
	kHidden,
	kNotAnArea
};


class DirectWindow : public BDirectWindow {
public:
	DirectWindow(float left)
		:
		BDirectWindow(BRect(left, 100, left + 63, 163), "direct buffers",
			B_TITLED_WINDOW, B_NOT_CLOSABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS),
		fState(kWaiting),
		fArea(-1)
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		if ((info->buffer_state & B_DIRECT_MODE_MASK) != B_DIRECT_STOP)
			atomic_set(&fState, _CheckBuffer(info));
	}

	//!	Waits for the buffer, and returns the area it is in.
	area_id WaitForBuffer()
	{
		const bigtime_t end = system_time() + kConnectTimeout;
		int32 state;
		while ((state = atomic_get(&fState)) == kWaiting
			|| state == kHidden) {
			if (system_time() > end) {
				finish(kCannotRun, state == kHidden
					? "the window is covered" : "the window isn't connected");
			}
			snooze(5000);
		}
		if (state == kNotAnArea)
			finish(kCannotRun, "the frame buffer is not in an area");
		if (state == kInvalid)
			finish(kFailed, "a window got a buffer it cannot use");
		return fArea;
	}

private:
	//!	Writes to the first visible pixel, if that is inside of the area.
	int32 _CheckBuffer(const direct_buffer_info* info)
	{
		fArea = area_for(info->bits);
		area_info area;
		if (fArea < 0 || get_area_info(fArea, &area) != B_OK)
			return info->bits == NULL ? kInvalid : kNotAnArea;
		if (info->clip_list_count == 0)
			return kHidden;

		const clipping_rect& clip = info->clip_list[0];
		if (clip.left < 0 || clip.top < 0 || info->bytes_per_row <= 0)
			return kInvalid;
		uint64 offset = (uint8*)info->bits - (uint8*)area.address
			+ (uint64)clip.top * info->bytes_per_row
			+ (uint64)clip.left * (info->bits_per_pixel / 8);
		if (offset >= area.size || (area.protection & B_WRITE_AREA) == 0)
			return kInvalid;

		volatile uint8* pixel = (uint8*)area.address + (size_t)offset;
		const uint8 old = *pixel;
		const uint8 inverted = (uint8)~old;
		*pixel = inverted;
		const bool written = *pixel == inverted;
		*pixel = old;
		return written ? kValid : kInvalid;
	}

private:
	int32	fState;
	area_id	fArea;
};


static DirectWindow*
open_window(float left)
{
	DirectWindow* window = new DirectWindow(left);
	window->Show();
	return window;
}


//!	Returns after the window has been deleted.
static void
close_window(DirectWindow* window)
{
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	window->Quit();
}


static bool
is_mapped(area_id area)
{
	area_info info;
	return get_area_info(area, &info) == B_OK;
}


static int32
count_areas()
{
	int32 count = 0;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		count++;
	return count;
}


static void
print_libgame()
{
	int32 cookie = 0;
	image_info info;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strstr(info.name, "libgame.so") != NULL)
			printf("testing %s\n", info.name);
	}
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
	BApplication app(kSignature, &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	print_libgame();

	// The first window also maps what stays, such as fonts.
	DirectWindow* warmUp = open_window(100);
	warmUp->WaitForBuffer();
	close_window(warmUp);

	const int32 areasBefore = count_areas();
	int32 kept = 0;
	for (int32 i = 0; i < kWindows; i++) {
		DirectWindow* window = open_window(100);
		area_id area = window->WaitForBuffer();
		close_window(window);
		if (is_mapped(area))
			kept++;
	}
	printf("areas of this team: %d before, %d after %d windows\n",
		(int)areasBefore, (int)count_areas(), (int)kWindows);
	printf("ok: every window gets a buffer\n");
	printf("%s: %d of %d buffers are still mapped after closing the window\n",
		kept == 0 ? "ok" : "WRONG", (int)kept, (int)kWindows);

	DirectWindow* first = open_window(100);
	first->WaitForBuffer();
	DirectWindow* second = open_window(300);
	area_id area = second->WaitForBuffer();
	close_window(first);
	const bool stays = is_mapped(area);
	printf("%s: closing a window leaves the buffer of another one\n",
		stays ? "ok" : "WRONG");
	close_window(second);

	check_server();
	if (kept != 0 || !stays)
		finish(kFailed, "direct windows don't release their buffers correctly");
	finish(kPassed, "direct windows release their buffers");
	return kPassed;
}
