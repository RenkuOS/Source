/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_view_bitmap_test.cpp
	\brief Tests that view bitmaps are still there after a restart of
		app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone, and connects again. As far as this program can tell,
	that is a new app_server, which knows nothing about its bitmaps.

	This tests libbe, not app_server. It opens a window above all others, don't
	cover it.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <new>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private


static const rgb_color kWhite = { 255, 255, 255, 255 };
static const rgb_color kRed = { 200, 0, 0, 255 };
static const rgb_color kGreen = { 0, 200, 0, 255 };
static const rgb_color kBlue = { 0, 0, 200, 255 };
static const BPoint kInside(5, 5);

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 40 s\n";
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


//!	Creates a bitmap, in \a memory if that isn't NULL.
static BBitmap*
new_bitmap(rgb_color color, void* memory = NULL)
{
	if (memory == NULL)
		memory = operator new(sizeof(BBitmap));
	BBitmap* bitmap = new(memory) BBitmap(BRect(0, 0, 9, 9), B_RGB32);
	if (bitmap->InitCheck() != B_OK)
		cannot_run("cannot create a bitmap");
	uint8* bits = (uint8*)bitmap->Bits();
	for (int32 i = 0; i < (int32)bitmap->BitsLength(); i += 4) {
		bits[i] = color.blue;
		bits[i + 1] = color.green;
		bits[i + 2] = color.red;
		bits[i + 3] = 255;
	}
	return bitmap;
}


//!	Whether \a color appears at \a where in the \a view on screen.
static bool
shows(BView* view, BPoint where, rgb_color color)
{
	if (!view->LockLooper())
		cannot_run("cannot lock the window");
	view->ConvertToScreen(&where);
	view->UnlockLooper();

	BBitmap pixel(BRect(0, 0, 0, 0), B_RGB32);
	BRect rect(where, where);
	for (int i = 0; i < 30; i++) {
		if (BScreen().ReadBitmap(&pixel, false, &rect) != B_OK)
			cannot_run("cannot read the screen");
		const uint8* bits = (const uint8*)pixel.Bits();
		if (bits[0] == color.blue && bits[1] == color.green
			&& bits[2] == color.red)
			return true;
		snooze(50000);
	}
	return false;
}


static BView*
add_view(BWindow* window, int32 index)
{
	BRect frame(0, 0, 39, 39);
	frame.OffsetBy(index * 80 + 10, 10);
	BView* view = new BView(frame, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	window->AddChild(view);
	return view;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(40);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ReconnectViewBitmapTest",
		&status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	BWindow* window = new BWindow(BRect(100, 100, 589, 179),
		"reconnect view bitmap", B_TITLED_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_AVOID_FOCUS);

	BBitmap* red = new_bitmap(kRed);
	BBitmap* green = new_bitmap(kGreen);

	BView* plain = add_view(window, 0);
	plain->SetViewBitmap(red);

	// app_server moves this bitmap to the new corner
	BView* resized = add_view(window, 1);
	resized->SetViewBitmap(red, red->Bounds(),
		BRect(30, 30, 39, 39), B_FOLLOW_RIGHT | B_FOLLOW_BOTTOM, 0);
	resized->ResizeBy(20, 10);

	// not part of the state
	BView* pushed = add_view(window, 2);
	pushed->PushState();
	pushed->SetViewBitmap(green, green->Bounds(), green->Bounds(),
		B_FOLLOW_LEFT | B_FOLLOW_TOP, B_TILE_BITMAP);
	pushed->PopState();

	BView* cleared = add_view(window, 3);
	cleared->SetViewBitmap(red);
	cleared->ClearViewBitmap();

	// loses its bitmap even without a restart
	BView* removed = add_view(window, 4);
	removed->SetViewBitmap(red);
	removed->RemoveSelf();
	window->AddChild(removed);

	// Another bitmap gets the address of the deleted one.
	BView* deleted = add_view(window, 5);
	BBitmap* bitmap = new_bitmap(kRed);
	deleted->SetViewBitmap(bitmap);
	bitmap->~BBitmap();
	BBitmap* blue = new_bitmap(kBlue, bitmap);

	window->Show();
	if (!shows(plain, kInside, kRed) || !shows(resized, BPoint(55, 45), kRed)
		|| !shows(resized, BPoint(35, 35), kWhite)
		|| !shows(pushed, BPoint(25, 25), kGreen)
		|| !shows(cleared, kInside, kWhite) || !shows(removed, kInside, kWhite)
		|| !shows(deleted, kInside, kRed))
		cannot_run("the views don't look right before the restart");

	for (int32 round = 1; round <= 2; round++) {
		printf("restart %d\n", (int)round);
		reconnect(window);
		report("bitmap", shows(plain, kInside, kRed));
		report("bitmap that followed the view's corner",
			shows(resized, BPoint(55, 45), kRed)
				&& shows(resized, BPoint(35, 35), kWhite));
		report("tiled bitmap set in a pushed state",
			shows(pushed, BPoint(25, 25), kGreen));
		report("cleared bitmap stays away", shows(cleared, kInside, kWhite));
		report("bitmap of a view that was removed stays away",
			shows(removed, kInside, kWhite));
		report("another bitmap does not take the place of a deleted one",
			shows(deleted, kInside, kWhite));
	}

	if (window->LockLooper()) {
		resized->ResizeBy(-20, -10);
		resized->Invalidate();
		window->UnlockLooper();
	}
	report("the bitmap still follows the corner",
		shows(resized, BPoint(35, 35), kRed));

	if (window->Lock())
		window->Quit();
	delete red;
	delete green;
	delete blue;

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
