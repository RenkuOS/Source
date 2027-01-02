/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	\file clip_mask_chain_test.cpp
	\brief Tests many clips in the same drawing state of a view.

	ClipToShape() and ClipToPicture() intersect with the clips before them. A
	bad app_server keeps the mask of every one of them until the view is gone,
	and visits them recursively when the view is moved or deleted: a few
	thousand exhaust the stack of its window thread, and it crashes at the guard
	pages of that. Nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static const int32 kClips = 5000;
	// The recursion needs 96 to 160 bytes for each, the stack has 256 kB.
static const int64 kMaxGrowth = 4 * 1024 * 1024;
	// 5000 masks have 21 MB

static team_id sServer;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static bool sFailed = false;
static BBitmap* sBitmap;
static BRect sClip;
	// what the clips leave of the view, except for the bars in it
static bool sBars = false;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	static const char* const kNames[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s: %s\n", kNames[result], sStep, reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watch_server(void*)
{
	// 50 s; the test needs a few on a Raspberry Pi
	for (int32 i = 0; i < 500; i++) {
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(sFailResult, "app_server is gone");
		if (info.debugger_nub_thread >= 0)
			finish(sFailResult, "app_server is in the debugger");
		snooze(100000);
	}
	finish(sFailResult, "not done in time");
	return B_OK;
}


static int64
server_memory()
{
	int64 size = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(sServer, &cookie, &info) == B_OK)
		size += info.ram_size;
	return size;
}


static void
add_rect(BShape& shape, BRect rect)
{
	shape.MoveTo(rect.LeftTop());
	shape.LineTo(rect.RightTop());
	shape.LineTo(rect.RightBottom());
	shape.LineTo(rect.LeftBottom());
	shape.Close();
}


//!	Returns 1 if this has to be drawn, 0 if not, -1 if it doesn't matter.
static int
expected_at(BPoint point)
{
	if (!sBars) {
		// The edges are anti-aliased.
		return sClip.InsetByCopy(1.6, 1.6).Contains(point) ? 1
			: sClip.InsetByCopy(-1.6, -1.6).Contains(point) ? -1 : 0;
	}
	const int32 row = (int32)point.y % 8;
	if (row == 1 || row == 2)
		return 0;
	return row >= 5 && row <= 6 && sClip.Contains(point) ? 1 : -1;
}


//!	Fills the view and compares its pixels.
static bool
check_pixels(BView* view, const char* what)
{
	view->PushState();
	view->PopState();
		// makes app_server look at the place and size of the view
	view->Sync();
	memset(sBitmap->Bits(), 0xff, sBitmap->BitsLength());
	view->SetHighColor(0, 0, 0);
	view->FillRect(view->Bounds());
	view->Sync();
	const BRect frame = view->Frame();
	bool passed = true;
	for (int32 y = 0; passed && y <= frame.IntegerHeight(); y++) {
		const uint8* pixel = (const uint8*)sBitmap->Bits()
			+ (y + (int32)frame.top) * sBitmap->BytesPerRow()
			+ (int32)frame.left * 4;
		for (int32 x = 0; passed && x <= frame.right - frame.left; x++) {
			const int drawn = expected_at(BPoint(x + 0.5, y + 0.5));
			passed = drawn < 0 || pixel[x * 4 + 1] == (drawn == 1 ? 0 : 255);
			if (!passed)
				printf("  (%d, %d) is %d\n", (int)x, (int)y,
					pixel[x * 4 + 1]);
		}
	}
	printf("%s, %s: %s\n", sStep, what, passed ? "ok" : "WRONG");
	fflush(stdout);
	sFailed |= !passed;
	return passed;
}


//!	Clips to the same two squares again and again, to each twice in a row.
static void
test_many(bool pictures)
{
	const BRect rects[2] = { BRect(8, 8, 72, 72), BRect(24, 16, 88, 80) };
	BShape shapes[2];
	BPicture recordings[2];
	sClip = rects[0] & rects[1];

	BView* view = new BView(BRect(10, 8, 109, 107), "view", B_FOLLOW_NONE,
		B_WILL_DRAW);
	sBitmap->AddChild(view);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	for (int32 i = 0; i < 2; i++) {
		add_rect(shapes[i], rects[i]);
		view->BeginPicture(&recordings[i]);
		view->FillShape(&shapes[i]);
		view->EndPicture();
	}
	view->Sync();
	const int64 before = server_memory();
	for (int32 i = 0; i < kClips; i++) {
		if (pictures)
			view->ClipToPicture(&recordings[i / 2 % 2], B_ORIGIN, false);
		else
			view->ClipToShape(&shapes[i / 2 % 2]);
		if (i == 3) {
			if (!check_pixels(view, "4 clips"))
				finish(sFailResult, "even a few clips do not work");
			sFailResult = kFailed;
		}
	}
	view->Sync();
	const int64 growth = server_memory() - before;
	printf("%s, 5000 clips: app_server grew by %d kB, limit %d kB\n", sStep,
		(int)(growth / 1024), (int)(kMaxGrowth / 1024));
	sFailed |= growth > kMaxGrowth;

	check_pixels(view, "5000 clips");
	view->MoveBy(20, 30);
	check_pixels(view, "view moved");
	view->ResizeBy(15, 25);
	check_pixels(view, "view enlarged");
	view->RemoveSelf();
	delete view;
}


/*!	All bars are wider than the view, so app_server cuts their masks to it.
	What becomes visible when the view is enlarged may stay clipped, but the
	bars must not be drawn.
*/
static void
test_bars()
{
	sBars = true;
	BView* view = new BView(BRect(10, 8, 73, 71), "view", B_FOLLOW_NONE,
		B_WILL_DRAW);
	sBitmap->AddChild(view);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	for (int32 round = 0; round < 2; round++) {
		sClip = view->Bounds();
		view->ClipToPicture(NULL);
		for (int32 i = 0; i < 40; i++) {
			BShape bar;
			add_rect(bar, BRect(-10, i * 8, 200, i * 8 + 4));
			view->ClipToInverseShape(&bar);
		}
		check_pixels(view, round == 0 ? "small view" : "set again");
		view->ResizeTo(119, 319);
		check_pixels(view, "view enlarged");
	}
}


int
main()
{
	status_t status;
	BApplication app("application/x-vnd.Renku-ClipMaskChainTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect to app_server");
	sServer = BPrivate::AppServerLink().TargetTeam();
	if (resume_thread(spawn_thread(watch_server, "watchdog", B_NORMAL_PRIORITY,
			NULL)) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	BBitmap bitmap(BRect(0, 0, 159, 335), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sBitmap = &bitmap;
	sStep = "shapes";
	test_many(false);
	sStep = "pictures";
	test_many(true);
	sStep = "40 inverse shapes";
	test_bars();
	finish(sFailed ? kFailed : kPassed, "all done");
	return kCannotRun;
}
