/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file tiled_bitmap_edges_test.cpp
	\brief Tests that a tiled view bitmap is drawn up to the last pixel.

	Paints a window red, checks that on the screen, and has a part of it redrawn
	whose last row and column are where a tile starts. No red may be left there.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum { kBlue = 0xff, kGreen = 0xff00, kRed = 0xff0000 };

static const int32 kSize = 60, kTile = 10;
static team_id sServer = -1;
static int32 sDraws;


//!	Exits at once, also while libbe waits for app_server.
static void
finish(int result, const char* message)
{
	const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kResults[result], message);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	team_info info;
	int32 i = 0;
	while (i++ < 300 && get_team_info(sServer, &info) == B_OK
		&& info.debugger_nub_thread < 0)
		snooze(100000);
	finish(kFailed, i > 300 ? "timeout" : "app_server crashed");
	return B_OK;
}


class TestView : public BView {
public:
	TestView(BRect frame) : BView(frame, "view", B_FOLLOW_NONE, B_WILL_DRAW) {}
	virtual void Draw(BRect) { atomic_add(&sDraws, 1); }
};


//!	Unlocks the window, and locks it again when it was redrawn.
static void
wait_for_redraw(BWindow* window, int32 oldDraws)
{
	window->Unlock();
	for (int32 i = 0; atomic_get(&sDraws) == oldDraws; i++) {
		if (i == 1000)
			finish(kCannotRun, "the window is not redrawn");
		snooze(10000);
	}
	snooze(200000);
		// in case that was the first update
	window->Lock();
}


//!	Returns how many pixels are wrong in \a redrawn. All others must be red.
static int32
count_wrong(BWindow* window, BRect frame, BRect redrawn, uint32 tiling)
{
	window->Sync();
	BBitmap screen(frame.OffsetToCopy(B_ORIGIN), B_RGB32);
	if (BScreen().ReadBitmap(&screen, false, &frame) != B_OK)
		finish(kCannotRun, "cannot read the screen");

	int32 wrong = 0;
	for (int32 i = 0; i < kSize * kSize; i++) {
		const int32 x = i % kSize, y = i / kSize;
		const uint32 color = ((const uint32*)screen.Bits())[i] & 0xffffff;
		const bool tiled = (x < kTile || (tiling & B_TILE_BITMAP_X) != 0)
			&& (y < kTile || (tiling & B_TILE_BITMAP_Y) != 0);
		if (redrawn.Contains(BPoint(x, y)))
			wrong += color != (tiled ? kGreen : kBlue);
		else if (color != kRed)
			finish(kCannotRun, "the window is not red, or it is covered");
	}
	return wrong;
}


int
main()
{
	BApplication app("application/x-vnd.Renku-TiledBitmapEdgesTest");
	sServer = BPrivate::AppServerLink().TargetTeam();
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	BBitmap tile(BRect(0, 0, kTile - 1, kTile - 1), B_RGB32);
	for (int32 i = 0; i < kTile * kTile; i++)
		((uint32*)tile.Bits())[i] = 0xff000000 | kGreen;

	const BRect frame(100, 100, 99 + kSize, 99 + kSize);
	BWindow* window = new BWindow(frame, "tiled bitmap edges",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL,
		B_AVOID_FOCUS | B_NOT_CLOSABLE);
	BView* view = new TestView(frame.OffsetToCopy(B_ORIGIN));
	window->AddChild(view);
	view->SetViewColor(0, 0, 255);
	window->Show();
	window->Lock();
	const char* const kNames[] = { "x only", "y only", "both directions" };
	int result = kPassed;
	for (uint32 tiling = B_TILE_BITMAP_X; tiling <= B_TILE_BITMAP; tiling++) {
		int32 draws = atomic_get(&sDraws);
		view->SetViewBitmap(&tile, B_FOLLOW_LEFT_TOP, tiling);
		wait_for_redraw(window, draws);
		view->SetHighColor(255, 0, 0);
		view->FillRect(view->Bounds());
		count_wrong(window, frame, BRect(), 0);
		draws = atomic_get(&sDraws);
		const BRect part(5, 5, 2 * kTile, 2 * kTile);
		view->Invalidate(part);
		wait_for_redraw(window, draws);
		const int32 wrong = count_wrong(window, frame, part, tiling);
		printf("tiled in %s: %s, %d pixels wrong\n", kNames[tiling - 1],
			wrong == 0 ? "ok" : "WRONG", (int)wrong);
		result = wrong == 0 ? result : kFailed;
	}

	window->Quit();
	finish(result, "done");
}
