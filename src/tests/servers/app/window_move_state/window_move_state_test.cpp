/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that a view draws the same after it was moved on the screen.

	The view sets a transform, a clipping or a pattern only once, when it is
	attached. Then its window is moved or resized, or the view is moved in the
	window, and it has to draw again. Everything must look as it did at first,
	already after the first redraw.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <DirectWindow.h>
#include <Picture.h>
#include <Screen.h>
#include <Shape.h>
#include <View.h>
#include <Window.h>
#include <WindowScreen.h>


static const int32 kWidth = 180;
static const int32 kHeight = 140;
static const bigtime_t kTimeout = 3000000;

enum { kTransform, kShape, kPicture, kPattern, kStateCount };
static const char* const kStates[] = { "transform", "ClipToShape()",
	"ClipToPicture()", "pattern" };

enum { kMoveWindow, kResizeWindow, kMoveView, kOutsideOfDraw, kChangeCount };
static const char* const kChanges[] = { "window moved",
	"window resized, B_FOLLOW_RIGHT", "view moved",
	"window moved, drawn outside of Draw()" };


class TestView : public BView {
public:
	TestView(int state, uint32 resizingMode)
		:
		BView(BRect(0, 0, kWidth - 1, kHeight - 1), "test", resizingMode,
			B_WILL_DRAW),
		fState(state),
		fDrawCount(0)
	{
	}

	virtual void AttachedToWindow()
	{
		if (fState == kTransform) {
			BAffineTransform transform;
			transform.ScaleBy(2);
			SetTransform(transform);
		} else if (fState == kShape) {
			BShape shape;
			shape.MoveTo(BPoint(20, 20));
			shape.LineTo(BPoint(120, 30));
			shape.LineTo(BPoint(60, 100));
			shape.Close();
			ClipToShape(&shape);
		} else if (fState == kPicture) {
			BPicture picture;
			BeginPicture(&picture);
			FillEllipse(BRect(20, 20, 119, 99));
			EndPicture();
			ClipToPicture(&picture);
		}
	}

	virtual void Draw(BRect)
	{
		DrawContents();
		fDrawCount++;
	}

	void DrawContents()
	{
		FillRect(BRect(20, 20, 59, 49),
			fState == kPattern ? B_MIXED_COLORS : B_SOLID_HIGH);
	}

	int32 CountDraws() const
	{
		return fDrawCount;
	}

private:
	int		fState;
	int32	fDrawCount;
};


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	exit(2);
}


//!	Draws the view again, and waits until this is done.
static void
redraw(BWindow* window, TestView* view, bool inDraw)
{
	if (window->LockWithTimeout(kTimeout) != B_OK)
		cannot_run("the window is locked");
	const int32 count = view->CountDraws();
	view->Invalidate();
	window->Unlock();

	const bigtime_t end = system_time() + kTimeout;
	while (true) {
		snooze(20000);
		if (window->LockWithTimeout(kTimeout) != B_OK)
			cannot_run("the window is locked");
		const bool done = view->CountDraws() > count;
		if (done && !inDraw) {
			// Replace what Draw() did. Neither sets the transform again, as
			// PushState() and PopState() would do.
			view->SetHighColor(255, 255, 255);
			view->DrawContents();
			view->SetHighColor(0, 0, 0);
			view->DrawContents();
		}
		view->Sync();
		window->Unlock();
		if (done)
			break;
		if (system_time() > end)
			cannot_run("the window isn't drawn");
	}
}


//!	Reads what the screen shows of the view.
static void
read_view(BWindow* window, BView* view, BBitmap* bitmap)
{
	snooze(100000);
		// the compositor might still be at it
	if (window->LockWithTimeout(kTimeout) != B_OK)
		cannot_run("the window is locked");
	BRect frame = view->ConvertToScreen(view->Bounds());
	window->Unlock();
	if (BScreen().ReadBitmap(bitmap, false, &frame) != B_OK)
		cannot_run("can't read the screen");
}


static int32
count_different(const BBitmap& a, const BBitmap& b)
{
	const uint32* first = (const uint32*)a.Bits();
	const uint32* second = (const uint32*)b.Bits();
	int32 count = 0;
	for (int32 i = 0; i < kWidth * kHeight; i++) {
		if (((first[i] ^ second[i]) & 0xffffff) != 0)
			count++;
	}
	return count;
}


static int32
count_black(const BBitmap& bitmap)
{
	const uint32* bits = (const uint32*)bitmap.Bits();
	int32 count = 0;
	for (int32 i = 0; i < kWidth * kHeight; i++) {
		if ((bits[i] & 0xffffff) == 0)
			count++;
	}
	return count;
}


//!	Returns the number of pixels that differ after the change.
static int32
test(int state, int change)
{
	BWindow* window = new BWindow(BRect(200, 200, 499, 449),
		"window_move_state_test", B_TITLED_WINDOW, B_AVOID_FOCUS);
	TestView* view = new TestView(state,
		change == kResizeWindow ? B_FOLLOW_RIGHT : B_FOLLOW_NONE);
	window->AddChild(view);
	window->Show();

	BBitmap first(BRect(0, 0, kWidth - 1, kHeight - 1), B_RGB32);
	BBitmap second(first.Bounds(), B_RGB32);
	const bool inDraw = change != kOutsideOfDraw;
	redraw(window, view, inDraw);
	read_view(window, view, &first);

	// Something else may be on top of it, like the screen saver.
	const int32 black = count_black(first);
	if (black < 300 || black > 5000
		|| (*(const uint32*)first.Bits() & 0xffffff) != 0xffffff) {
		cannot_run("the window can't be seen");
	}

	if (window->LockWithTimeout(kTimeout) != B_OK)
		cannot_run("the window is locked");
	switch (change) {
		case kMoveWindow:
		case kOutsideOfDraw:
			window->MoveBy(31, 18);
			break;
		case kResizeWindow:
			window->ResizeBy(31, 0);
			break;
		case kMoveView:
			view->MoveBy(31, 18);
			break;
	}
	view->Sync();
	window->Unlock();

	redraw(window, view, inDraw);
	read_view(window, view, &second);

	window->Lock();
	window->Quit();
	return count_different(first, second);
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-window_move_state_test");

	// wake up the screen
	set_mouse_position(1000, 700);
	set_mouse_position(1010, 700);
	// Without compositing, the screen itself is only read while a program has
	// direct access to it.
	BDirectWindow* directWindow = new BDirectWindow(BRect(20, 100, 50, 130),
		"direct", B_TITLED_WINDOW, B_AVOID_FOCUS);
	directWindow->Show();
	snooze(500000);
	printf("composited: %s\n", is_composited_desktop() ? "yes" : "no");

	int failures = 0;
	int count = 0;
	for (int state = 0; state < kStateCount; state++) {
		for (int change = 0; change < kChangeCount; change++) {
			count++;
			const int32 different = test(state, change);
			if (different != 0) {
				failures++;
				printf("%s, %s: %d pixels differ\n", kStates[state],
					kChanges[change], (int)different);
			}
		}
	}

	directWindow->Lock();
	directWindow->Quit();
	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
