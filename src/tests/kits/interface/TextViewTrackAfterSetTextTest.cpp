/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #18095: BTextView crashed in
	RealCharAt() ("invalid index supplied") when its text was replaced while
	the user was selecting words with a double click and drag. The mouse
	tracking kept its anchor offset into the old, longer text.

	Double clicks at the end of a text, replaces the text with a shorter one
	while the button is still down, and moves the mouse.
*/


#include <Application.h>
#include <TextView.h>
#include <Window.h>

#include <stdio.h>
#include <unistd.h>


static void
post_mouse(BWindow* window, BTextView* view, uint32 what, BPoint where,
	int32 clicks, uint32 buttons)
{
	window->Lock();
	BPoint screen = view->ConvertToScreen(where);
	window->Unlock();

	BMessage message(what);
	message.AddInt64("when", system_time());
	message.AddPoint("screen_where", screen);
	message.AddPoint("where", screen - window->Frame().LeftTop());
	message.AddPoint("be:view_where", where);
	message.AddInt32("buttons", buttons);
	message.AddInt32("modifiers", 0);
	if (what == B_MOUSE_DOWN)
		message.AddInt32("clicks", clicks);
	if (what == B_MOUSE_MOVED)
		message.AddInt32("be:transit", B_INSIDE_VIEW);
	window->PostMessage(&message, view);
	snooze(50000);
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-textview-track-test");

	BWindow* window = new BWindow(BRect(100, 100, 500, 200), "text",
		B_TITLED_WINDOW, 0);
	BTextView* view = new BTextView(BRect(0, 0, 400, 100), "text",
		BRect(0, 0, 390, 90), B_FOLLOW_ALL, B_WILL_DRAW);
	view->SetText("hello world foo bar baz and some more words");
	window->AddChild(view);
	window->Show();
	snooze(500000);

	window->Lock();
	BPoint end = view->PointAt(view->TextLength() - 2);
	end.y += 3;
	window->Unlock();

	// double click near the end, keep the button down
	post_mouse(window, view, B_MOUSE_DOWN, end, 1, B_PRIMARY_MOUSE_BUTTON);
	post_mouse(window, view, B_MOUSE_UP, end, 1, 0);
	post_mouse(window, view, B_MOUSE_DOWN, end, 2, B_PRIMARY_MOUSE_BUTTON);

	// the text shrinks while the selection is tracked
	window->Lock();
	view->SetText("x");
	window->Unlock();

	// drag to the left
	post_mouse(window, view, B_MOUSE_MOVED, BPoint(3, end.y), 0,
		B_PRIMARY_MOUSE_BUTTON);
	post_mouse(window, view, B_MOUSE_MOVED, BPoint(1, end.y), 0,
		B_PRIMARY_MOUSE_BUTTON);
	post_mouse(window, view, B_MOUSE_UP, BPoint(1, end.y), 1, 0);

	// still alive and answering?
	bool ok = window->LockWithTimeout(2000000) == B_OK;
	if (ok) {
		printf("PASS: the text view survived the drag\n");
		window->Quit();
		return 0;
	}
	printf("FAIL: the window is gone or stuck\n");
	_exit(1);
}
