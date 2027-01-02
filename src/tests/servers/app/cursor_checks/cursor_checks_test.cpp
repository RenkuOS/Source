/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file cursor_checks_test.cpp
	\brief Tests that the running app_server checks the cursors it is given.

	Sends cursors app_server cannot use, which it has to refuse. BCursor does
	not send most of them, so this uses the link to app_server directly. They
	are deleted again without being shown: a bad app_server would crash.

	Then shows a cursor with 8 bit pixels, which app_server has to convert, as
	it draws all cursors with 32 bit pixels. For this, a small window opens
	below the mouse pointer for a moment.

	A bad app_server accepts everything, but writes nothing out of bounds here,
	and reads at most 24 bytes too much.

	Dragging a bitmap is not tested: that needs a pressed mouse button, and
	nothing can read back the bitmap that is shown.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Cursor.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// All of it takes well below a second, a few on a Raspberry Pi under load.
static const bigtime_t kTimeout = 40 * 1000000LL;
static const bigtime_t kShowTimeout = 10 * 1000000LL;

static const int32 kSize = 8;

static team_id sServer = -1;
static bigtime_t sDeadline;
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
	while (true) {
		snooze(100000);
		check_server();
		if (system_time() > sDeadline)
			finish(kFailed, "no answer from app_server");
	}
	return B_OK;
}


/*!	Reads the reply to the message in \a link that creates a cursor, and
	deletes the cursor again.
*/
static status_t
finish_create(BPrivate::AppServerLink& link)
{
	status_t status;
	if (link.FlushWithReply(status) != B_OK)
		finish(kFailed, "no reply from app_server");

	int32 token;
	if (status == B_OK && link.Read<int32>(&token) == B_OK) {
		link.StartMessage(AS_DELETE_CURSOR);
		link.Attach<int32>(token);
		link.Flush();
	}
	return status;
}


static bool
report(const char* name, status_t status, bool valid)
{
	const bool passed = (status == B_OK) == valid;
	printf("%s: %s, %s (%s)\n", name, passed ? "ok" : "WRONG",
		status == B_OK ? "accepted" : "refused", strerror(status));
	return passed;
}


/*!	A bad app_server creates no buffer for \c no_space and \c empty. For
	\c overflow, the length of a row is 4 bytes, as is the buffer, and only
	those are copied.
*/
static int32
check_bitmaps()
{
	static const struct {
		const char*	name;
		BRect		rect;
		BPoint		hotSpot;
		color_space	space;
		int32		bytesPerRow;
		int32		size;
		bool		valid;
	} kChecks[] = {
		{ "good bitmap", BRect(0, 0, 7, 7), BPoint(1, 1), B_RGBA32, 32, 256,
			true },
		{ "no color space", BRect(0, 0, 7, 7), BPoint(1, 1), B_NO_COLOR_SPACE,
			32, 256, false },
		{ "color space without conversion", BRect(0, 0, 7, 7), BPoint(1, 1),
			B_HSV32, 32, 256, false },
		{ "empty", BRect(0, 0, -1, -1), BPoint(0, 0), B_RGBA32, 32, 256,
			false },
		{ "row length overflow", BRect(0, 0, 1 << 30, 0), BPoint(0, 0),
			B_RGBA32, 4, 4, false },
		{ "short rows", BRect(0, 0, 7, 7), BPoint(1, 1), B_RGBA32, 4, 256,
			false },
		{ "missing rows", BRect(0, 0, 7, 7), BPoint(1, 1), B_RGBA32, 32, 32,
			false },
		{ "hot spot NaN", BRect(0, 0, 7, 7), BPoint(NAN, NAN), B_RGBA32, 32,
			256, false }
	};
	static const uint8 kBits[256] = {};

	int32 failed = 0;
	for (size_t i = 0; i < sizeof(kChecks) / sizeof(kChecks[0]); i++) {
		BPrivate::AppServerLink link;
		link.StartMessage(AS_CREATE_CURSOR_BITMAP);
		link.Attach<BRect>(kChecks[i].rect);
		link.Attach<BPoint>(kChecks[i].hotSpot);
		link.Attach<color_space>(kChecks[i].space);
		link.Attach<int32>(kChecks[i].bytesPerRow);
		link.Attach<int32>(kChecks[i].size);
		link.Attach(kBits, kChecks[i].size);
		const status_t status = finish_create(link);
		if (!report(kChecks[i].name, status, kChecks[i].valid)) {
			if (kChecks[i].valid)
				finish(kCannotRun, "app_server refuses a good cursor");
			failed++;
		}
	}
	return failed;
}


//!	The cursors with 68 bytes: size, depth, hot spot y and x, and the bits.
static int32
check_data()
{
	static const struct {
		const char*	name;
		uint8		header[4];
		bool		valid;
	} kChecks[] = {
		{ "good data", { 16, 1, 7, 7 }, true },
		{ "data with size 255", { 255, 1, 7, 7 }, false },
		{ "data with depth 8", { 16, 8, 7, 7 }, false },
		{ "data with hot spot outside", { 16, 1, 16, 255 }, false }
	};

	int32 failed = 0;
	for (size_t i = 0; i < sizeof(kChecks) / sizeof(kChecks[0]); i++) {
		uint8 data[68] = {};
		memcpy(data, kChecks[i].header, sizeof(kChecks[i].header));

		BPrivate::AppServerLink link;
		link.StartMessage(AS_CREATE_CURSOR);
		link.Attach(data, sizeof(data));
		const status_t status = finish_create(link);
		if (!report(kChecks[i].name, status, kChecks[i].valid)) {
			if (kChecks[i].valid)
				finish(kCannotRun, "app_server refuses a good cursor");
			failed++;
		}
	}
	return failed;
}


/*!	Whether app_server now uses a cursor of our size that has \a color in all
	of its 32 bit pixels. \a _ours is whether at least the size matches.
*/
static bool
cursor_is(rgb_color color, bool& _ours)
{
	_ours = false;
	BBitmap* bitmap = NULL;
	BPoint hotSpot;
	if (get_mouse_bitmap(&bitmap, &hotSpot) != B_OK)
		return false;

	const color_space space = bitmap->ColorSpace();
	_ours = bitmap->Bounds() == BRect(0, 0, kSize - 1, kSize - 1);
	bool matches = _ours && (space == B_RGBA32 || space == B_RGB32);
	for (int32 y = 0; matches && y < kSize; y++) {
		const uint8* pixel = (const uint8*)bitmap->Bits()
			+ y * bitmap->BytesPerRow();
		for (int32 x = 0; x < kSize; x++, pixel += 4) {
			if (pixel[0] != color.blue || pixel[1] != color.green
				|| pixel[2] != color.red || pixel[3] != 255) {
				matches = false;
			}
		}
	}
	delete bitmap;
	return matches;
}


/*!	Shows a cursor with 32 bit pixels, to see whether our window is below the
	pointer, and then one with 8 bit pixels.
	\return \c kPassed, \c kFailed, or \c kCannotRun when it is not.
*/
static int
check_conversion()
{
	BPoint where;
	uint32 buttons;
	if (get_mouse(&where, &buttons) != B_OK)
		return kCannotRun;

	BWindow* window = new BWindow(BRect(where.x - 16, where.y - 16,
			where.x + 16, where.y + 16), "cursor checks",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS);
	window->AddChild(new BView(window->Bounds(), "view", B_FOLLOW_ALL, 0));
	window->Show();

	BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap good(bounds, B_RGBA32);
	BBitmap indexed(bounds, B_CMAP8);
	if (good.InitCheck() != B_OK || indexed.InitCheck() != B_OK)
		finish(kCannotRun, "cannot create a bitmap");
	memset(good.Bits(), 255, good.BitsLength());

	BScreen screen;
	const uint8 index = screen.IndexForColor(255, 0, 0);
	const rgb_color indexColor = screen.ColorForIndex(index);
	memset(indexed.Bits(), index, indexed.BitsLength());

	int result = kCannotRun;
	{
		BCursor goodCursor(&good, BPoint(0, 0));
		BCursor indexedCursor(&indexed, BPoint(0, 0));
		const rgb_color white = { 255, 255, 255, 255 };
		bool ours = false;

		// The window has to be on screen before the cursor is used.
		const bigtime_t end = system_time() + kShowTimeout;
		while (system_time() < end) {
			be_app->SetCursor(&goodCursor);
			if (cursor_is(white, ours)) {
				be_app->SetCursor(&indexedCursor);
				const bool matches = cursor_is(indexColor, ours);
				if (ours)
					result = matches ? kPassed : kFailed;
				break;
			}
			snooze(50000);
		}
		be_app->SetCursor(B_CURSOR_SYSTEM_DEFAULT);
	}

	// This also gives the pointer the cursor of the window below.
	if (window->Lock())
		window->Quit();
	return result;
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-CursorChecksTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	sDeadline = system_time() + kTimeout;
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	int32 failed = check_bitmaps() + check_data();
	const int conversion = check_conversion();
	printf("8 bit pixels: %s\n", conversion == kPassed ? "ok"
		: conversion == kFailed ? "WRONG, not converted"
		: "not tested, no window below the pointer");
	if (conversion == kFailed)
		failed++;

	check_server();
	if (failed > 0)
		finish(kFailed, "%d checks failed", (int)failed);
	if (conversion == kCannotRun)
		finish(kCannotRun, "all other checks passed");
	finish(kPassed, "all checks passed");
	return kCannotRun;
}
