/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_stack_moved_test.cpp
	\brief Moves a window from one window stack to another one.

	The window has to leave its old stack: otherwise moving the window that is
	left there also moves the other stack, and app_server keeps a pointer to
	the window after it closed. The test doesn't let it come that far.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Screen.h>
#include <Window.h>

#include <WindowStack.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static int sFailures;


static void
timed_out(int)
{
	const char kMessage[] = "FAIL: app_server doesn't answer\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(kFailed);
}


static void
check(const char* name, bool ok)
{
	printf("%s: %s\n", name, ok ? "ok" : "WRONG");
	fflush(stdout);
	if (!ok)
		sFailures++;
}


static BWindow*
open_window(BRect frame, const char* title)
{
	BWindow* window = new BWindow(frame, title, B_TITLED_WINDOW, 0);
	window->Show();
	window->Sync();
	return window;
}


//!	Asks app_server where the tabs of the window's stack are on the screen.
static BRect
tab_frame(BWindow* window)
{
	BMessage settings;
	BRect frame;
	window->GetDecoratorSettings(&settings);
	settings.FindRect("tab frame", &frame);
	return frame;
}


static void
add_window(BWindow* stack, BWindow* window)
{
	stack->Lock();
	BWindowStack(stack).AddWindow(window);
	stack->Unlock();
}


static bool
has_window(BWindow* stack, BWindow* window)
{
	stack->Lock();
	const bool hasWindow = BWindowStack(stack).HasWindow(window);
	stack->Unlock();
	return hasWindow;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(20);

	BApplication app("application/x-vnd.Renku-WindowStackMoved");
	if (!BScreen().Frame().Contains(BRect(0, 0, 639, 479))) {
		printf("CANNOT RUN: the screen is too small\n");
		return kCannotRun;
	}

	BWindow* first = open_window(BRect(80, 80, 280, 160), "first");
	BWindow* moved = open_window(BRect(80, 220, 280, 300), "moved");
	BWindow* second = open_window(BRect(360, 80, 560, 160), "second");

	add_window(first, moved);
	const bool stacked = has_window(first, moved)
		&& tab_frame(moved) == tab_frame(first);
	if (stacked) {
		add_window(second, moved);
		check("it is in the new stack", has_window(second, moved)
			&& tab_frame(moved) == tab_frame(second));
		check("it is not in the old stack", !has_window(first, moved));

		const BRect firstTab = tab_frame(first);
		const BRect secondTab = tab_frame(second);
		first->MoveBy(20, 160);
		check("the window left behind moves",
			tab_frame(first) == firstTab.OffsetByCopy(20, 160));
		check("the new stack stays", tab_frame(second) == secondTab
			&& tab_frame(moved) == secondTab);
	}

	// Without the fix, this window has to go before the one that was moved.
	first->Hide();
	first->Sync();

	if (!stacked) {
		printf("CANNOT RUN: the windows can't be stacked\n");
		_exit(kCannotRun);
	}
	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(sFailures == 0 ? kPassed : kFailed);
}
