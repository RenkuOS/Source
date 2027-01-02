/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file move_on_other_workspace_test.cpp
	\brief Tests moving a window while another workspace is shown.

	The window must be where its program moved it when its workspace is shown
	again. On its other workspaces it keeps its place. Needs three workspaces,
	and switches between them.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <InterfaceDefs.h>
#include <Window.h>

#include <WindowStack.h>


static const BPoint kFirst(100, 100), kSecond(300, 150), kMoved(200, 250);

static int32 sOldWorkspace;
static int sFailures;
static int sChecks;


static void
finish(int result, const char* message)
{
	activate_workspace(sOldWorkspace);
	const char* const kResults[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kResults[result], message);
	fflush(stdout);
	_exit(result);
}


static void
show_workspace(int32 workspace)
{
	activate_workspace(workspace);
	for (int i = 0; i < 40 && current_workspace() != workspace; i++)
		snooze(50000);
	if (current_workspace() != workspace)
		finish(2, "can't switch to another workspace");
	// The windows are told about their new place.
	snooze(300000);
}


static BWindow*
new_window(uint32 workspaces, window_look look = B_NO_BORDER_WINDOW_LOOK,
	uint32 flags = 0)
{
	return new BWindow(BRect(kFirst, kFirst + BPoint(99, 99)), "moved window",
		look, B_NORMAL_WINDOW_FEEL, flags | B_AVOID_FOCUS, workspaces);
}


static void
move(BWindow* window, BPoint where)
{
	window->Lock();
	window->MoveTo(where);
	window->Sync();
	window->Unlock();
	snooze(100000);
}


static void
check(const char* name, BWindow* window, BPoint expected)
{
	window->Lock();
	const BPoint where = window->Frame().LeftTop();
	window->Unlock();
	printf("%s: at (%g,%g), expected (%g,%g)%s\n", name, where.x, where.y,
		expected.x, expected.y, where == expected ? "" : " WRONG");
	sChecks++;
	if (where != expected)
		sFailures++;
}


static void
quit(BWindow* window)
{
	window->Lock();
	window->Quit();
}


int
main()
{
	alarm(100);
	BApplication app("application/x-vnd.RenkuOS-move_on_other_workspace_test");

	sOldWorkspace = current_workspace();
	if (count_workspaces() < 3)
		finish(2, "three workspaces are needed");
	const int32 home = 0, second = 1, away = 2;
	const uint32 both = 1 << home | 1 << second;

	show_workspace(home);
	BWindow* window = new_window(1 << home);
	window->Show();
	show_workspace(away);
	move(window, kMoved);
	show_workspace(home);
	check("on one workspace", window, kMoved);

	window->Hide();
	show_workspace(away);
	move(window, kSecond);
	show_workspace(home);
	window->Show();
	snooze(100000);
	check("hidden", window, kSecond);

	window->Minimize(true);
	snooze(300000);
	show_workspace(away);
	move(window, kMoved);
	show_workspace(home);
	window->Minimize(false);
	snooze(300000);
	check("minimized", window, kMoved);
	quit(window);

	show_workspace(away);
	window = new_window(1 << home);
	move(window, kSecond);
	window->Show();
	move(window, kMoved);
	show_workspace(home);
	check("never shown before", window, kMoved);

	show_workspace(away);
	window->SetWorkspaces(1 << second);
	move(window, kSecond);
	show_workspace(second);
	check("sent to another workspace", window, kSecond);
	quit(window);

	show_workspace(home);
	window = new_window(both);
	window->Show();
	show_workspace(second);
	move(window, kSecond);
	show_workspace(away);
	move(window, kMoved);
	show_workspace(second);
	check("on two workspaces, where it was last", window, kMoved);
	show_workspace(home);
	check("on two workspaces, the other one", window, kFirst);
	quit(window);

	window = new_window(both, B_NO_BORDER_WINDOW_LOOK,
		B_SAME_POSITION_IN_ALL_WORKSPACES);
	window->Show();
	show_workspace(away);
	move(window, kMoved);
	show_workspace(second);
	check("same position in all workspaces", window, kMoved);
	show_workspace(home);
	check("same position in all workspaces, the other one", window, kMoved);
	quit(window);

	window = new_window(1 << home, B_TITLED_WINDOW_LOOK);
	window->Show();
	BWindow* other = new_window(1 << home, B_TITLED_WINDOW_LOOK);
	other->Show();
	BWindowStack stack(window);
	if (stack.AddWindow(other) != B_OK)
		finish(2, "can't stack the windows");
	snooze(300000);
	show_workspace(away);
	move(window, kMoved);
	show_workspace(home);
	check("stacked", window, kMoved);
	check("stacked, the other window", other, kMoved);
	quit(other);
	quit(window);

	char message[64];
	snprintf(message, sizeof(message), "%d of %d checks failed", sFailures,
		sChecks);
	finish(sFailures == 0 ? 0 : 1, message);
}
