/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file tiled_window_workspaces_test.cpp
	\brief Tests that a tiled window stays on its workspace when the other one
		leaves all of them.

	Tiles two windows, minimizes them, and switches to another workspace. Then
	the first window becomes a floating one that has no window to float above,
	or its program is killed. (A window that is closed normally is restored
	first, and then leaves the group.) Without the fix, the second one moves to
	the current workspace in both cases, and takes the first one with it.

	When the program was killed, app_server keeps a pointer to the deleted
	window. So without the fix this is only tried with --vm: use it only where
	app_server may crash.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Application.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <Window.h>

#include <DesktopLink.h>
#include <ServerProtocol.h>
#include <StackAndTilePrivate.h>


using namespace BPrivate;


enum { kPassed, kFailed, kCannotRun };

static int32 sFirstWorkspace;
static pid_t sOther = -1;


static void
timed_out(int)
{
	const char kMessage[] = "FAIL: app_server doesn't answer\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(kFailed);
}


static bool
switch_workspace(int32 workspace)
{
	activate_workspace(workspace);
	for (int32 i = 0; i < 40 && current_workspace() != workspace; i++)
		snooze(50000);
	return current_workspace() == workspace;
}


static void
finish(int result, const char* reason)
{
	if (sOther > 0)
		kill(sOther, SIGKILL);
	switch_workspace(sFirstWorkspace);
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


static BWindow*
open_window(float left, const char* title)
{
	BWindow* window = new BWindow(BRect(left, 100, left + 200, 250), title,
		B_TITLED_WINDOW, B_AVOID_FOCUS);
	window->Show();
	window->Sync();
	return window;
}


static int64
id_of(BWindow* window)
{
	BMessage settings;
	int64 id = 0;
	if (window->GetDecoratorSettings(&settings) == B_OK)
		settings.FindInt64("window_id", &id);
	return id;
}


static bool
wait_until_minimized(BWindow* window)
{
	for (int32 i = 0; i < 40 && !window->IsMinimized(); i++)
		snooze(50000);
	window->Sync();
	return window->IsMinimized();
}


/*!	The program that is killed. Writes the id of its window to \a output, and a
	byte when it is minimized.
*/
static int
run_other(int output)
{
	alarm(30);
	BApplication app("application/x-vnd.Renku-TiledWindowOther");
	BWindow* window = open_window(100, "tiled 1");
	const int64 id = id_of(window);
	write(output, &id, sizeof(id));
	if (wait_until_minimized(window))
		write(output, "", 1);
	close(output);
	while (true)
		pause();
	return 0;
}


//!	Starts the program, and returns the id of its window.
static int64
start_other(const char* path, int* _input)
{
	int fds[2];
	if (pipe(fds) != 0)
		finish(kCannotRun, "cannot create a pipe");
	sOther = fork();
	if (sOther == 0) {
		char output[16];
		snprintf(output, sizeof(output), "%d", fds[1]);
		execl(path, path, "--other", output, (char*)NULL);
		_exit(1);
	}
	close(fds[1]);
	*_input = fds[0];

	int64 id;
	if (sOther < 0 || read(fds[0], &id, sizeof(id)) != (ssize_t)sizeof(id))
		finish(kCannotRun, "cannot start the other program");
	return id;
}


static void
add_area(BMessage& group, int32 left, int64 id)
{
	if (id == 0)
		finish(kCannotRun, "a window has no Stack & Tile id");

	BMessage area;
	area.AddInt32("left_tab", left);
	area.AddInt32("right_tab", left + 1);
	area.AddInt32("top_tab", 0);
	area.AddInt32("bottom_tab", 1);
	area.AddInt64("window", id);
	group.AddMessage("area", &area);
}


//!	Tiles the windows side by side, like Deskbar when it restores a group.
static void
tile(int64 left, int64 right)
{
	BMessage group;
	group.AddInt32("htab_count", 2);
	group.AddInt32("vtab_count", 3);
	add_area(group, 0, left);
	add_area(group, 1, right);

	char buffer[4096];
	const ssize_t size = group.FlattenedSize();
	if (size > (ssize_t)sizeof(buffer)
		|| group.Flatten(buffer, sizeof(buffer)) != B_OK)
		finish(kCannotRun, "cannot flatten the group");

	DesktopLink link;
	link.StartMessage(AS_TALK_TO_DESKTOP_LISTENER);
	link.Attach<port_id>(link.ReceiverPort());
	link.Attach<int32>(kMagicSATIdentifier);
	link.Attach<int32>(kRestoreGroup);
	link.Attach<int32>(size);
	link.Attach(buffer, size);
	int32 code;
	if (link.FlushWithReply(code) != B_OK || code != B_OK)
		finish(kCannotRun, "cannot tile the windows");
}


/*!	Returns whether the second window stays on its workspace. With \a path, the
	first one belongs to that program, which is killed.
*/
static bool
test(const char* name, const char* path)
{
	BWindow* first = NULL;
	int64 firstID;
	int input = -1;
	if (path != NULL)
		firstID = start_other(path, &input);
	else {
		first = open_window(100, "tiled 1");
		firstID = id_of(first);
	}
	BWindow* second = open_window(400, "tiled 2");
	tile(firstID, id_of(second));

	// app_server asks the first one to do the same
	second->Minimize(true);
	char byte;
	if (!wait_until_minimized(second) || (first != NULL
			? !wait_until_minimized(first) : read(input, &byte, 1) != 1))
		finish(kCannotRun, "the windows are not minimized together");

	const uint32 workspaces = second->Workspaces();
	if (workspaces != 1UL << sFirstWorkspace)
		finish(kCannotRun, "the window is not on the current workspace");
	if (!switch_workspace(sFirstWorkspace == 0 ? 1 : 0))
		finish(kCannotRun, "cannot switch the workspace");

	if (first == NULL) {
		int status;
		kill(sOther, SIGKILL);
		waitpid(sOther, &status, 0);
		sOther = -1;
		close(input);
	} else
		first->SetFeel(B_FLOATING_SUBSET_WINDOW_FEEL);

	// app_server takes a moment to notice that a program is gone
	for (int32 i = 0; i < 40 && second->Workspaces() == workspaces; i++)
		snooze(50000);
	const uint32 newWorkspaces = second->Workspaces();
	const bool passed = newWorkspaces == workspaces;
	printf("%s: %s: workspaces %#x, before %#x\n", passed ? "ok" : "WRONG",
		name, (unsigned)newWorkspaces, (unsigned)workspaces);
	fflush(stdout);

	if (first != NULL) {
		first->Lock();
		first->Quit();
	}
	second->Lock();
	second->Quit();
	if (!switch_workspace(sFirstWorkspace))
		finish(kCannotRun, "cannot switch back to the first workspace");
	return passed;
}


int
main(int argc, char** argv)
{
	if (argc > 2 && strcmp(argv[1], "--other") == 0)
		return run_other(atoi(argv[2]));
	const bool vm = argc > 1 && strcmp(argv[1], "--vm") == 0;

	signal(SIGALRM, timed_out);
	alarm(30);

	BApplication app("application/x-vnd.Renku-TiledWindowWorkspaces");
	sFirstWorkspace = current_workspace();
	if (count_workspaces() < 2)
		finish(kCannotRun, "there is only one workspace");

	const bool floating = test("the other window gets floating", NULL);
	if (!floating && !vm)
		finish(kFailed, "killing a program is not tried without --vm");
	const bool killed = test("the other program is killed", argv[0]);
	finish(floating && killed ? kPassed : kFailed, "all checks are done");
}
