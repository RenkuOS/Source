/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_closed_in_drag_test.cpp
	\brief Closes a window while it is dragged, or another one is dragged to it.

	When a window is dragged with the Option key held, Stack & Tile highlights
	it and the window it would snap to. When one of them closes by itself, the
	other one must lose its highlight: if it doesn't, app_server still has a
	pointer to the closed window, and uses it with the next event. A window is
	also closed while its tab is slid; there, only a crash is noticed. At last,
	windows are stacked and tiled that way, and nothing closes.

	The input events are simulated, don't use the mouse meanwhile.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Autolock.h>
#include <Bitmap.h>
#include <Locker.h>
#include <Screen.h>
#include <Window.h>

#include <AppServerLink.h>
#include <MessagePrivate.h>
#include <WindowStack.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };

static const bigtime_t kTimeout = 45 * 1000000LL;
static const bigtime_t kSettleTime = 800000;
	// a window may wobble after it was dragged
static const float kMinContrast = 8;
static const BRect kTargetFrame(330, 200, 610, 370);
static const BRect kDraggedFrame(330, 470, 610, 640);

static team_id sServer = -1;
static port_info sEventPort;
static BLocker sEventLock("events");
static BPoint sOldWhere;
static int32 sButtons;
static int32 sFinished;
static int sFailures;


//!	Sends an event to app_server, as input_server does.
static void
write_event(uint32 what, int32 modifiers, BPoint where = B_ORIGIN,
	int32 buttons = 0)
{
	BMessage event(what);
	event.AddInt64("when", system_time());
	event.AddInt32("modifiers", modifiers);
	if (what != B_MODIFIERS_CHANGED) {
		event.AddPoint("where", where);
		event.AddInt32("buttons", buttons);
	}
	BAutolock _(sEventLock);
	BMessenger reply;
	BMessage::Private(event).SendMessage(sEventPort.port, sEventPort.team, 0,
		500000, false, reply);
}


//!	Releases what is pressed, prints the result, and exits at once.
static void
finish(int result, const char* message)
{
	// The watchdog and the main thread may both get here.
	while (atomic_add(&sFinished, 1) != 0)
		snooze(kTimeout);

	// never unlocked, so that nothing is pressed again
	sEventLock.Lock();
	if (sEventPort.team > 0) {
		write_event(B_MODIFIERS_CHANGED, 0);
		if (sButtons != 0)
			write_event(B_MOUSE_UP, 0, sOldWhere);
		write_event(B_MOUSE_MOVED, 0, sOldWhere);
	}

	if (sFailures > 0)
		result = kFailed;
	const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kResults[result], message);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(50000);
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0)
			finish(kFailed, "app_server crashed");
	}
	finish(kFailed, "not done in time");
	return B_OK;
}


//!	Moves the mouse, or presses or releases its button.
static void
set_mouse(BPoint where, int32 buttons, int32 modifiers = 0)
{
	snooze(30000);
		// app_server moves a window every 13 ms at most
	{
		BAutolock _(sEventLock);
		write_event(buttons == sButtons ? B_MOUSE_MOVED : buttons != 0
			? B_MOUSE_DOWN : B_MOUSE_UP, modifiers, where, buttons);
		sButtons = buttons;
	}

	const bigtime_t end = system_time() + 3000000;
	BPoint current;
	uint32 currentButtons = 0;
	while (get_mouse(&current, &currentButtons) != B_OK || current != where
		|| (int32)currentButtons != buttons) {
		if (system_time() > end)
			finish(kCannotRun, "the simulated mouse doesn't arrive");
		snooze(5000);
	}
}


static BWindow*
open_window(BRect frame, uint32 flags, window_look look = B_TITLED_WINDOW_LOOK)
{
	// Without buttons, all of the tab can be used to drag it.
	flags |= B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE;
	BWindow* window = new BWindow(frame, "window closed in drag", look,
		B_NORMAL_WINDOW_FEEL, flags);
	window->Show();
	window->Sync();
	return window;
}


//!	Asks app_server where the tab is on the screen.
static BRect
tab_frame(BWindow* window)
{
	BMessage settings;
	BRect frame;
	window->GetDecoratorSettings(&settings);
	if (settings.FindRect("tab frame", &frame) != B_OK)
		finish(kCannotRun, "a window has no tab");
	return frame;
}


//!	Returns the average of red + green + blue in a part of the screen.
static float
brightness(BRect rect)
{
	BBitmap bitmap(rect.OffsetToCopy(B_ORIGIN), B_RGB32);
	if (BScreen().ReadBitmap(&bitmap, false, &rect) != B_OK)
		finish(kCannotRun, "cannot read the screen");
	const uint8* bits = (const uint8*)bitmap.Bits();
	float sum = 0;
	for (int32 i = 0; i < bitmap.BitsLength(); i++)
		sum += i % 4 != 3 ? bits[i] : 0;
	return sum * 4 / bitmap.BitsLength();
}


/*!	Drags a window next to another, or onto its tab, and closes one of them.
	The highlight of the other one has to go away.
*/
static void
check_snapping(const char* name, bool tile, bool closeDragged)
{
	BWindow* target = open_window(kTargetFrame, B_AVOID_FOCUS);
	BWindow* dragged = open_window(kDraggedFrame, 0);
	const BRect targetTab = tab_frame(target);
	const BRect tab = tab_frame(dragged);
	const float unit = floorf(tab.Height());
	const float border = kTargetFrame.left - targetTab.left;
	const float right = kTargetFrame.right + 1;
	const BPoint to = tile ? BPoint(right + border + 4, targetTab.top + 4)
		: targetTab.LeftTop() + BPoint(-3 * unit, floorf(unit * 0.8));

	// Look at the upper part of both tabs, or at the borders that touch.
	BRect rect(floorf(unit / 2), floorf(unit * 0.15), floorf(unit * 1.5),
		floorf(unit * 0.6));
	if (tile)
		rect.Set(0, unit * 2, border - 1, unit * 4);
	const BRect draggedRect = rect.OffsetByCopy(to);
	const BRect targetRect = rect.OffsetByCopy(tile ? right : targetTab.left,
		targetTab.top);

	snooze(kSettleTime);
	const float before = brightness(targetRect);
	const BPoint grab = tab.LeftTop() + BPoint(4 * unit, floorf(unit / 2));
	const BPoint drop = grab + to - tab.LeftTop();
	set_mouse(grab, 0);
	set_mouse(grab, B_PRIMARY_MOUSE_BUTTON);
	set_mouse(drop, B_PRIMARY_MOUSE_BUTTON);
	snooze(kSettleTime);
	const float placed = brightness(draggedRect);
	const float targetPlaced = brightness(targetRect);
	write_event(B_MODIFIERS_CHANGED, B_OPTION_KEY);
	snooze(kSettleTime);
	const float contrast = fabsf(brightness(draggedRect) - placed);
	const float targetContrast = fabsf(brightness(targetRect) - targetPlaced);
	if (tab_frame(dragged).LeftTop() != to
		|| min_c(contrast, targetContrast) < kMinContrast) {
		printf("%s: contrast %g and %g\n", name, contrast, targetContrast);
		finish(kCannotRun, "the windows are not highlighted");
	}

	(closeDragged ? dragged : target)->Lock();
	(closeDragged ? dragged : target)->Quit();
	snooze(kSettleTime);
	const bool ok = closeDragged
		? fabsf(brightness(targetRect) - before) < targetContrast / 2
		: fabsf(brightness(draggedRect) - placed) < contrast / 2;
	printf("%s: %s\n", name, ok ? "ok" : "WRONG, still highlighted");
	sFailures += !ok;

	// All of these used the closed window.
	const BPoint away = drop + BPoint(0, 5 * unit);
	set_mouse(away, B_PRIMARY_MOUSE_BUTTON);
	write_event(B_MODIFIERS_CHANGED, 0);
	write_event(B_MODIFIERS_CHANGED, closeDragged ? B_OPTION_KEY : 0);
	write_event(B_MODIFIERS_CHANGED, 0);
	set_mouse(away, 0);
	(closeDragged ? target : dragged)->Lock();
	(closeDragged ? target : dragged)->Quit();
}


static void
check_sliding()
{
	BWindow* window = open_window(kDraggedFrame, 0);
	const BRect tab = tab_frame(window);
	const BPoint grab = tab.LeftTop() + BPoint(40, floorf(tab.Height() / 2));
	set_mouse(grab, 0);
	set_mouse(grab, B_PRIMARY_MOUSE_BUTTON, B_SHIFT_KEY);
	set_mouse(grab + BPoint(20, 0), B_PRIMARY_MOUSE_BUTTON);
	snooze(50000);
	if (tab_frame(window).left <= tab.left)
		finish(kCannotRun, "the tab can't be slid");
	window->Lock();
	window->Quit();
	set_mouse(grab, B_PRIMARY_MOUSE_BUTTON);
	set_mouse(grab, 0);
}


//!	Drags a window with the Option key held; releasing the button joins it.
static void
option_drag(BWindow* window, BPoint to)
{
	const BRect tab = tab_frame(window);
	const BPoint grab(2 * floorf(tab.Height()), floorf(tab.Height() / 2));
	set_mouse(tab.LeftTop() + grab, 0);
	set_mouse(tab.LeftTop() + grab, B_PRIMARY_MOUSE_BUTTON);
	write_event(B_MODIFIERS_CHANGED, B_OPTION_KEY);
	// While a window moves, Stack & Tile still sees the mouse where it was
	// before, and that has to be over the tab: end with a small step.
	set_mouse(to + grab - BPoint(4, 0), B_PRIMARY_MOUSE_BUTTON);
	set_mouse(to + grab, B_PRIMARY_MOUSE_BUTTON);
	set_mouse(to + grab, 0);
	write_event(B_MODIFIERS_CHANGED, 0);
	snooze(kSettleTime);
}


static bool
has_window(BWindow* stack, BWindow* window)
{
	BAutolock _(stack);
	return BWindowStack(stack).HasWindow(window);
}


static void
check_stacked(const char* name, BWindow* stack, BWindow* window, BWindow* old)
{
	const bool inStack = has_window(stack, window);
	const bool inOld = has_window(old, window);
	const BRect a = tab_frame(stack);
	const BRect b = tab_frame(window);
	const bool ok = inStack && !inOld && a == b;
	printf("%s: %s", name, ok ? "ok\n" : "WRONG");
	if (!ok) {
		printf(", HasWindow %d, in the other %d, tabs (%g, %g, %g, %g) and "
			"(%g, %g, %g, %g)\n", inStack, inOld, a.left, a.top, a.right,
			a.bottom, b.left, b.top, b.right, b.bottom);
	}
	sFailures += !ok;
}


//!	Moves a window, and checks how far the tab of another one moves with it.
static void
check_moved(const char* name, BWindow* window, BWindow* other, bool together)
{
	const BPoint old = tab_frame(other).LeftTop();
	window->MoveBy(-20, 20);
	const BPoint moved = tab_frame(other).LeftTop() - old;
	const BPoint expected = together ? BPoint(-20, 20) : B_ORIGIN;
	const bool ok = fabsf(moved.x - expected.x) <= 1
		&& fabsf(moved.y - expected.y) <= 1;
	printf("%s: %s, moved by %g, %g\n", name, ok ? "ok" : "WRONG", moved.x,
		moved.y);
	sFailures += !ok;
}


static void
check_joining()
{
	BWindow* first = open_window(BRect(640, 300, 920, 400), 0);
	BWindow* second = open_window(kDraggedFrame, 0);
	BWindow* third = open_window(kTargetFrame, 0);
	const BRect tab = tab_frame(third);
	const BPoint overTab(-floorf(tab.Height()), floorf(tab.Height() * 0.8));

	option_drag(first, tab_frame(second).LeftTop() + overTab);
	check_stacked("dragged onto a tab", second, first, third);

	// The second window has the left tab of the stack.
	option_drag(second, tab.LeftTop() + overTab);
	check_stacked("dragged to another stack", third, second, first);
	check_moved("the new stack stays", first, third, false);

	const float border = kTargetFrame.left - tab.left;
	option_drag(first, BPoint(kTargetFrame.right + border + 5, tab.top + 4));
	check_moved("tiled windows move together", first, third, true);
}


int
main()
{
	BApplication app("application/x-vnd.Renku-WindowClosedInDrag");
	sServer = BPrivate::AppServerLink().TargetTeam();
	uint32 buttons;
	if (get_mouse(&sOldWhere, &buttons) != B_OK || buttons != 0
		|| (modifiers() & B_OPTION_KEY) != 0)
		finish(kCannotRun, "somebody is using the mouse or the keyboard");
	if (!BScreen().Frame().Contains(BRect(0, 0, 960, 690)))
		finish(kCannotRun, "the screen is too small");
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (get_port_info(find_port("input server target"), &sEventPort) != B_OK
		|| resume_thread(thread) != B_OK)
		finish(kCannotRun, "no port for input events, or no watchdog");

	// The same background everywhere. It has no border, so nothing snaps to it.
	open_window(BRect(150, 120, 950, 680), B_AVOID_FOCUS,
		B_NO_BORDER_WINDOW_LOOK);

	check_snapping("window to stack onto closes", false, false);
	check_snapping("window to tile with closes", true, false);
	check_snapping("dragged window closes over a tab", false, true);
	check_snapping("dragged window closes next to another", true, true);
	check_sliding();
	check_joining();

	// a crash may take a moment to show
	snooze(kSettleTime);
	finish(kPassed, "app_server still runs");
}
