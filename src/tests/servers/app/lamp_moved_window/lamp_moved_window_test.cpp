/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file lamp_moved_window_test.cpp
	\brief Tests that a window is drawn completely when it changes during the
		lamp effect.

	Minimizes and restores a window, and moves it, resizes it, hides it and so
	on while it still pours out of the Deskbar, or into it. Once the effect has
	ended, the screen must look the same as after everything was drawn again.

	Needs the composited desktop, and turns its lamp effect on. A second process
	puts the setting back, also when this one is killed.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Message.h>
#include <Messenger.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>
#include <WindowStack.h>


enum { kPassed, kFailed, kCannotRun };

enum {
	kNothing, kMove, kEnlarge, kShrink, kMoveAndEnlarge, kMoveTwice, kHide,
	kMinimizeAgain, kSendAway, kClose, kMoveStacked, kCloseMinimized,
	kMoveMinimized, kCaseCount
};

static const char* const kNames[] = { "nothing else", "moved", "enlarged",
	"made smaller", "moved and enlarged", "moved twice", "hidden",
	"minimized again", "sent to another workspace", "closed",
	"moved in a stack", "closed while it is minimized",
	"moved while it is minimized, and restored" };

static const uint32 kGreen = 0x00c800;
static const bigtime_t kSettleTime = 900000;
	// longer than the effect takes

static BRect sScreenFrame;
static BRect sDeskbarFrame;
static int sGuardPipe = -1;
static pid_t sGuard = -1;


static void
finish(int result, const char* message)
{
	const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kResults[result], message);
	fflush(stdout);
	close(sGuardPipe);
	if (sGuard > 0)
		waitpid(sGuard, NULL, 0);
	_exit(result);
}


//!	The guard puts the setting back when the pipe is closed.
static void
timed_out(int)
{
	const char kMessage[] = "CANNOT RUN: no answer from app_server\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(kCannotRun);
}


static bool
get_lamp_effect(bool& lamp)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_GET_COMPOSITED_LAMP_EFFECT);
	int32 status;
	return link.FlushWithReply(status) == B_OK && status == B_OK
		&& link.Read<bool>(&lamp) == B_OK;
}


static void
set_lamp_effect(bool lamp)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_SET_COMPOSITED_LAMP_EFFECT);
	link.Attach<bool>(lamp);
	link.Flush();
}


/*!	Waits until the test is over, no matter how, and puts the setting back that
	it was told.
*/
static void
run_guard(int input)
{
	setsid();
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);

	char old;
	if (read(input, &old, 1) != 1)
		_exit(0);
	char unused;
	while (read(input, &unused, 1) > 0)
		;
	alarm(10);
	BApplication app("application/x-vnd.RenkuOS-lamp_moved_window_guard");
	set_lamp_effect(old != 0);
	bool lamp;
	get_lamp_effect(lamp);
		// It has been handled when this returns.
	_exit(0);
}


//!	Like BDeskbar::Frame(), which would wait forever for a hanging Deskbar.
static void
find_deskbar()
{
	BMessage request(B_GET_PROPERTY);
	request.AddSpecifier("Frame");
	request.AddSpecifier("Window", (int32)0);
	BMessage reply;
	if (BMessenger("application/x-vnd.Be-TSKB").SendMessage(&request, &reply,
			2000000, 2000000) != B_OK
		|| reply.FindRect("result", &sDeskbarFrame) != B_OK) {
		finish(kCannotRun, "the Deskbar doesn't answer");
	}
	sDeskbarFrame.InsetBy(-20, -20);
}


static void
read_screen(BBitmap& bitmap)
{
	if (BScreen().ReadBitmap(&bitmap, false, &sScreenFrame) != B_OK)
		finish(kCannotRun, "can't read the screen");
}


static BWindow*
open_window(BRect frame, window_look look, window_feel feel, uint32 flags,
	rgb_color color)
{
	BWindow* window = new BWindow(frame, "lamp", look, feel, flags);
	BView* view = new BView(window->Bounds(), "color", B_FOLLOW_ALL,
		B_WILL_DRAW);
	view->SetViewColor(color);
	window->AddChild(view);
	window->Show();
	window->Sync();
	return window;
}


static void
close_window(BWindow* window)
{
	window->Lock();
	window->Quit();
}


//!	How many pixels of \a frame, in the screen, are green.
static int32
count_green(const BBitmap& bitmap, BRect frame)
{
	const int32 perRow = bitmap.BytesPerRow() / 4;
	int32 count = 0;
	for (int32 y = (int32)frame.top; y <= (int32)frame.bottom; y++) {
		const uint32* row = (const uint32*)bitmap.Bits() + y * perRow;
		for (int32 x = (int32)frame.left; x <= (int32)frame.right; x++) {
			if ((row[x] & 0xffffff) == kGreen)
				count++;
		}
	}
	return count;
}


static int32
area_of(BRect frame)
{
	return (frame.IntegerWidth() + 1) * (frame.IntegerHeight() + 1);
}


//!	Waits until a part of the window is seen on its way.
static void
wait_for_effect(BBitmap& bitmap, BRect frame)
{
	const bigtime_t end = system_time() + 2000000;
	while (system_time() < end) {
		read_screen(bitmap);
		if (count_green(bitmap, sScreenFrame) > 0
			&& count_green(bitmap, frame) < area_of(frame)) {
			return;
		}
		snooze(3000);
	}
	finish(kCannotRun, "the effect can't be seen");
}


/*!	Returns how many pixels of the screen are wrong after \a what was done
	during the effect.
*/
static int32
test(int what)
{
	const BRect start(80, 120, 319, 279);
	const rgb_color green = { 0, 200, 0, 255 };
	BBitmap seen(sScreenFrame, B_RGB32);
	BBitmap redrawn(sScreenFrame, B_RGB32);

	BWindow* window = open_window(start, B_TITLED_WINDOW_LOOK,
		B_NORMAL_WINDOW_FEEL, 0, green);
	BWindow* other = NULL;
	if (what == kMoveStacked) {
		other = open_window(start, B_TITLED_WINDOW_LOOK,
			B_NORMAL_WINDOW_FEEL, 0, green);
		BWindowStack stack(window);
		if (stack.AddWindow(other) != B_OK)
			finish(kCannotRun, "can't stack the windows");
	}
	snooze(kSettleTime);
	read_screen(seen);
	if (count_green(seen, start) != area_of(start))
		finish(kCannotRun, "the window can't be seen");

	window->Minimize(true);
	if (what != kCloseMinimized && what != kMoveMinimized) {
		snooze(kSettleTime);
		window->Minimize(false);
	}
	wait_for_effect(seen, start);

	BRect expected = start;
	window->Lock();
	switch (what) {
		case kMove:
		case kMoveStacked:
			window->MoveBy(150, 60);
			expected.OffsetBy(150, 60);
			break;
		case kEnlarge:
			window->ResizeBy(120, 90);
			expected.right += 120;
			expected.bottom += 90;
			break;
		case kShrink:
			window->ResizeBy(-100, -50);
			expected.right -= 100;
			expected.bottom -= 50;
			break;
		case kMoveAndEnlarge:
			window->MoveBy(-30, 50);
			window->ResizeBy(100, 40);
			expected.OffsetBy(-30, 50);
			expected.right += 100;
			expected.bottom += 40;
			break;
		case kMoveTwice:
			window->MoveBy(150, 60);
			window->Sync();
			snooze(100000);
			window->MoveBy(-200, 90);
			expected.OffsetBy(-50, 150);
			break;
		case kHide:
			window->Hide();
			expected = BRect();
			break;
		case kMinimizeAgain:
			window->Minimize(true);
			expected = BRect();
			break;
		case kSendAway:
			window->SetWorkspaces(1 << (1 - min_c(current_workspace(), 1)));
			expected = BRect();
			break;
		case kClose:
		case kCloseMinimized:
			window->Quit();
			window = NULL;
			expected = BRect();
			break;
		case kMoveMinimized:
			window->MoveBy(150, 60);
			window->Minimize(false);
			expected.OffsetBy(150, 60);
			break;
	}
	if (window != NULL)
		window->Unlock();
	snooze(kSettleTime);
	read_screen(seen);

	// Everything is drawn again when a window that covers it goes away.
	const rgb_color black = { 0, 0, 0, 255 };
	BWindow* cover = open_window(sScreenFrame, B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_AVOID_FOCUS, black);
	snooze(200000);
	close_window(cover);
	snooze(300000);
	read_screen(redrawn);
	if (count_green(redrawn, expected) != area_of(expected)
		|| (!expected.IsValid() && count_green(redrawn, sScreenFrame) > 0)) {
		finish(kCannotRun, "the window is not where it should be");
	}

	// The Deskbar changes by itself.
	const int32 perRow = seen.BytesPerRow() / 4;
	int32 wrong = 0;
	for (int32 y = 0; y <= sScreenFrame.IntegerHeight(); y++) {
		const uint32* a = (const uint32*)seen.Bits() + y * perRow;
		const uint32* b = (const uint32*)redrawn.Bits() + y * perRow;
		for (int32 x = 0; x <= sScreenFrame.IntegerWidth(); x++) {
			if (((a[x] ^ b[x]) & 0xffffff) != 0
				&& !sDeskbarFrame.Contains(BPoint(x, y))) {
				wrong++;
			}
		}
	}

	if (other != NULL)
		close_window(other);
	if (window != NULL)
		close_window(window);
	snooze(200000);
	return wrong;
}


int
main()
{
	int fds[2];
	if (pipe(fds) != 0)
		finish(kCannotRun, "can't create a pipe");
	sGuard = fork();
	if (sGuard == 0) {
		close(fds[1]);
		run_guard(fds[0]);
	}
	close(fds[0]);
	sGuardPipe = fds[1];
	if (sGuard < 0)
		finish(kCannotRun, "can't start the second process");

	signal(SIGALRM, timed_out);
	alarm(10);
	BApplication app("application/x-vnd.RenkuOS-lamp_moved_window_test");
	bool lamp;
	if (!get_lamp_effect(lamp))
		finish(kCannotRun, "app_server doesn't know the lamp effect");
	const char old = lamp;
	if (write(sGuardPipe, &old, 1) != 1)
		finish(kCannotRun, "can't tell the second process the setting");
	set_lamp_effect(true);
	if (!get_lamp_effect(lamp) || !lamp)
		finish(kCannotRun, "can't turn the lamp effect on");
	alarm(95);

	find_deskbar();
	sScreenFrame = BScreen().Frame();
	const rgb_color blue = { 0, 0, 200, 255 };
	BWindow* backdrop = open_window(sScreenFrame, B_NO_BORDER_WINDOW_LOOK,
		B_NORMAL_WINDOW_FEEL, B_AVOID_FOCUS, blue);

	int failures = 0;
	for (int what = 0; what < kCaseCount; what++) {
		if (what == kSendAway && count_workspaces() < 2)
			continue;
		const int32 wrong = test(what);
		printf("%s: %d pixels wrong\n", kNames[what], (int)wrong);
		fflush(stdout);
		if (wrong > 0)
			failures++;
	}
	close_window(backdrop);

	char message[64];
	snprintf(message, sizeof(message), "%d of %d cases failed", failures,
		(int)kCaseCount);
	finish(failures == 0 ? kPassed : kFailed, message);
}
