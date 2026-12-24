/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #18095: BTextView crashed in
	RealCharAt() ("invalid index supplied") when its text was replaced while
	the user was selecting words with a double click and drag. The mouse
	tracking kept its anchor offset into the old, longer text.

	Double and triple clicks at the end of a text, replaces the text with a
	shorter one while the button is still down, and moves the mouse. Then
	calls the public functions that take an offset or a line number with
	values from before the text was shortened or emptied.

	Usage: TextViewTrackAfterSetTextTest [double|triple|calls]
	Without an argument all three parts run.
*/


#include <Application.h>
#include <TextView.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>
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


/*!	Clicks \a clicks times near the end of a text, replaces the text with a
	shorter one while the button is still down, and drags to the left.
	Two clicks select by words, three by lines.
*/
static void
drag_after_set_text(BWindow* window, BTextView* view, int32 clicks)
{
	// not a continuation of the clicks before
	snooze(1000000);

	window->Lock();
	view->SetText("hello world foo bar baz and some more words");
	BPoint end = view->PointAt(view->TextLength() - 2);
	end.y += 3;
	window->Unlock();

	// click near the end, keep the button down after the last one
	for (int32 i = 1; i <= clicks; i++) {
		if (i > 1)
			post_mouse(window, view, B_MOUSE_UP, end, 1, 0);
		post_mouse(window, view, B_MOUSE_DOWN, end, i,
			B_PRIMARY_MOUSE_BUTTON);
	}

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
}


static bool
check(bool condition, const char* what)
{
	if (!condition)
		printf("FAIL: %s\n", what);
	return condition;
}


/*!	The calls an application makes with offsets and line numbers of its
	own: they have to cope with ones that are from before the text became
	shorter or empty.
*/
static bool
stale_offsets_in_calls(BTextView* view)
{
	bool ok = true;
	int32 from = -1;
	int32 to = -1;

	view->SetText("hello world foo bar baz and some more words");
	view->SetText("x");
	view->FindWord(40, &from, &to);
	ok &= check(from == 1 && to == 1, "FindWord() past a shortened text");
	view->FindWord(0, &from, &to);
	ok &= check(from == 0 && to == 1, "FindWord() in a shortened text");
	ok &= check(view->TextHeight(0, 5) > 0, "TextHeight() of lines that are "
		"gone");
	ok &= check(view->TextHeight(3, 7) > 0, "TextHeight() past the last line");
	ok &= check(!view->CanEndLine(40), "CanEndLine() past the text");
	ok &= check(view->ByteAt(40) == 0, "ByteAt() past the text");
	ok &= check(view->LineAt(40) == 0, "LineAt() past the text");
	ok &= check(view->OffsetAt(9) == 1, "OffsetAt() of a line that is gone");

	view->SetText("");
	from = to = -1;
	view->FindWord(40, &from, &to);
	ok &= check(from == 0 && to == 0, "FindWord() past an empty text");
	from = to = -1;
	view->FindWord(0, &from, &to);
	ok &= check(from == 0 && to == 0, "FindWord() in an empty text");
	ok &= check(view->TextHeight(0, 5) >= 0, "TextHeight() of an empty text");
	ok &= check(view->TextHeight(3, 7) >= 0, "TextHeight() past an empty "
		"text");
	ok &= check(view->LineHeight(4) > 0, "LineHeight() in an empty text");
	ok &= check(view->CanEndLine(0), "CanEndLine() in an empty text");
	ok &= check(!view->CanEndLine(40), "CanEndLine() past an empty text");
	ok &= check(view->LineAt(40) == 0, "LineAt() past an empty text");
	ok &= check(view->OffsetAt(9) == 0, "OffsetAt() of a line of an empty "
		"text");

	return ok;
}


int
main(int argc, char** argv)
{
	const char* part = argc > 1 ? argv[1] : NULL;

	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-textview-track-test");

	BWindow* window = new BWindow(BRect(100, 100, 500, 200), "text",
		B_TITLED_WINDOW, 0);
	BTextView* view = new BTextView(BRect(0, 0, 400, 100), "text",
		BRect(0, 0, 390, 90), B_FOLLOW_ALL, B_WILL_DRAW);
	window->AddChild(view);
	window->Show();
	snooze(500000);

	if (part == NULL || strcmp(part, "double") == 0)
		drag_after_set_text(window, view, 2);
	if (part == NULL || strcmp(part, "triple") == 0)
		drag_after_set_text(window, view, 3);

	// still alive and answering?
	if (window->LockWithTimeout(2000000) != B_OK) {
		printf("FAIL: the window is gone or stuck\n");
		_exit(1);
	}
	printf("PASS: the text view survived the drags\n");

	bool ok = true;
	if (part == NULL || strcmp(part, "calls") == 0) {
		ok = stale_offsets_in_calls(view);
		if (ok)
			printf("PASS: stale offsets in calls\n");
	}
	window->Quit();
	return ok ? 0 : 1;
}
