/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_subset_test.cpp
	\brief Tests on which workspaces app_server has subset windows.

	A modal subset window has to be on the workspaces of the windows in its
	subset. All windows of this test are on the last of the 32 workspaces
	app_server knows, which normally don't exist, so they can't be seen.

	With the argument --closed-parent, it closes windows that are still in the
	subset of a dialog. Without the fix, app_server then uses deleted windows
	and may crash, so do that only in a virtual machine. New windows are likely,
	but not certain, to get the memory of the closed ones, and the dialog then
	follows them. With the guarded heap (LD_PRELOAD=libroot_debug.so
	MALLOC_DEBUG=gr), app_server should crash each time.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <Window.h>


static const uint32 kParentWorkspace = 1UL << 31;
static const uint32 kOtherWorkspace = 1UL << 30;
static const uint32 kUnrelatedWorkspace = 1UL << 29;

static const int kRounds = 10;
static const int kUnrelatedCount = 16;

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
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


static BWindow*
create_window(uint32 workspaces, bool show)
{
	BWindow* window = new BWindow(BRect(100, 100, 139, 129), "parent",
		B_TITLED_WINDOW, B_AVOID_FOCUS | B_AVOID_FRONT, workspaces);
	if (show) {
		window->Show();
		window->Sync();
	}
	return window;
}


static BWindow*
create_dialog()
{
	BWindow* dialog = new BWindow(BRect(120, 120, 159, 149), "dialog",
		B_TITLED_WINDOW_LOOK, B_MODAL_SUBSET_WINDOW_FEEL, B_AVOID_FOCUS);
	dialog->Show();
	dialog->Sync();
	return dialog;
}


static void
close_window(BWindow* window)
{
	if (window->Lock())
		window->Quit();
}


static void
add(BWindow* dialog, BWindow* parent)
{
	if (dialog->AddToSubset(parent) != B_OK)
		cannot_run("cannot add to the subset");
}


static void
remove(BWindow* dialog, BWindow* parent)
{
	if (dialog->RemoveFromSubset(parent) != B_OK)
		cannot_run("cannot remove from the subset");
}


static void
test_added_twice()
{
	BWindow* parent = create_window(kParentWorkspace, true);
	BWindow* dialog = create_dialog();
	report("not in any subset", dialog->Workspaces() == 0);

	add(dialog, parent);
	report("added", dialog->Workspaces() == kParentWorkspace);
	add(dialog, parent);
	remove(dialog, parent);
	report("added twice and removed", dialog->Workspaces() == 0);

	// Without the fix, it is still in there.
	remove(dialog, parent);
	close_window(dialog);
	close_window(parent);
}


static void
test_shown_later()
{
	BWindow* parent = create_window(kParentWorkspace, false);
	BWindow* dialog = create_dialog();
	add(dialog, parent);
	report("the parent is hidden", dialog->Workspaces() == 0);

	parent->Show();
	parent->Sync();
	report("the parent is shown on another workspace",
		dialog->Workspaces() == kParentWorkspace);

	remove(dialog, parent);
	close_window(dialog);
	close_window(parent);
}


static void
test_closed_parent()
{
	bool stays = true;
	bool follows = true;
	for (int round = 0; round < kRounds; round++) {
		BWindow* parent = create_window(kParentWorkspace, true);
		BWindow* dialog = create_dialog();
		add(dialog, parent);
		close_window(parent);
		snooze(100000);
			// app_server deletes it in its own time
		if (dialog->Workspaces() != kParentWorkspace)
			stays = false;

		BWindow* unrelated[kUnrelatedCount];
		for (int i = 0; i < kUnrelatedCount; i++)
			unrelated[i] = create_window(kUnrelatedWorkspace, true);

		BWindow* other = create_window(kOtherWorkspace, true);
		add(dialog, other);
		const uint32 workspaces = dialog->Workspaces();
		if (workspaces != kOtherWorkspace) {
			printf("round %d: on workspaces %#lx, expected %#lx\n", round,
				(unsigned long)workspaces, (unsigned long)kOtherWorkspace);
			follows = false;
		}

		close_window(dialog);
		close_window(other);
		for (int i = 0; i < kUnrelatedCount; i++)
			close_window(unrelated[i]);
	}
	report("stays where it was when the parent is closed", stays);
	report("follows only the other parent after that", follows);
}


int
main(int argc, char** argv)
{
	const bool closedParent = argc == 2
		&& strcmp(argv[1], "--closed-parent") == 0;
	if (argc != 1 && !closedParent) {
		fprintf(stderr, "usage: %s [--closed-parent]\n", argv[0]);
		return 2;
	}

	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-WindowSubsetTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	test_added_twice();
	test_shown_later();
	if (closedParent)
		test_closed_parent();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
