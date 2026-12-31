/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_subset_test.cpp
	\brief Tests that window subsets outlast a restart of app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone. It then drops the connection and connects again, and so
	do the windows, in the order the test wants them to. Last, the parent does so
	while its thread waits for the dialog and only calls UpdateIfNeeded().

	This tests libbe, not app_server. The windows are on the last of the 32
	workspaces app_server knows, which normally doesn't exist, so they can't be
	seen. A modal window is on the workspaces of the windows in its subset, and
	on none if there aren't any.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <Application.h>
#include <Message.h>
#include <OS.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>
#include <WindowInfo.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private


static const uint32 kWorkspaces = 1UL << 31;

static const uint32 kMsgWait = 'wait';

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


//!	A window that can wait like BAlert::Go() does.
class WaitingWindow : public BWindow {
public:
	WaitingWindow()
		:
		BWindow(BRect(100, 100, 179, 159), "parent", B_TITLED_WINDOW,
			B_AVOID_FOCUS | B_AVOID_FRONT, kWorkspaces),
		fDisconnected(create_sem(0, "disconnected")),
		fContinue(create_sem(0, "continue")),
		fDone(0),
		fSeenWorkspaces(0)
	{
		if (fDisconnected < 0 || fContinue < 0)
			cannot_run("no semaphores");
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgWait) {
			BWindow::MessageReceived(message);
			return;
		}

		// The window stays locked here, so no other thread can do this.
		fLink->SetTargetTeam(-1);
		release_sem(fDisconnected);
		acquire_sem(fContinue);

		for (int i = 0; i < 200 && atomic_get(&fDone) == 0; i++) {
			UpdateIfNeeded();
			if (fLink->TargetTeam() >= 0)
				atomic_set(&fSeenWorkspaces, (int32)Workspaces());
			snooze(50000);
		}
	}

	sem_id	fDisconnected;
	sem_id	fContinue;
	int32	fDone;
	int32	fSeenWorkspaces;
};


/*!	Waits until app_server has deleted the windows from before the reconnect.
	They have the same tokens, so it could add one of them to a subset, and
	would keep a pointer to it.
*/
static void
wait_until_windows_are_gone()
{
	for (int i = 0; i < 100; i++) {
		int32 count = -1;
		free(get_token_list(be_app->Team(), &count));
		if (count == 0)
			return;
		snooze(50000);
	}
	cannot_run("app_server keeps the old windows");
}


static void
wait_until_connected(BWindow* window)
{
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
	cannot_run("a window did not connect again");
}


/*!	Connects this program and its windows to app_server again, \a last after
	\a first.
*/
static void
reconnect(BWindow* first, BWindow* last)
{
	if (!first->Lock() || !last->Lock())
		cannot_run("cannot lock the windows");
	first->fLink->SetTargetTeam(-1);
	last->fLink->SetTargetTeam(-1);

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");

	wait_until_windows_are_gone();
	first->Unlock();
	wait_until_connected(first);
	last->Unlock();
	wait_until_connected(last);
}


//!	Whether \a window gets to be on \a workspaces, and stays there.
static bool
is_on(BWindow* window, uint32 workspaces)
{
	for (int i = 0; i < 20 && window->Workspaces() != workspaces; i++)
		snooze(50000);
	snooze(200000);
	return window->Workspaces() == workspaces;
}


static BWindow*
create_dialog(BWindow* parent)
{
	BWindow* dialog = new BWindow(BRect(120, 120, 159, 149), "dialog",
		B_TITLED_WINDOW_LOOK, B_MODAL_SUBSET_WINDOW_FEEL, B_AVOID_FOCUS);
	if (dialog->AddToSubset(parent) != B_OK)
		cannot_run("cannot add to the subset");
	dialog->Show();
	if (!is_on(dialog, kWorkspaces))
		cannot_run("the dialog is not on the workspace of its parent");
	return dialog;
}


static void
test_waiting_parent(WaitingWindow* parent, BWindow* dialog)
{
	if (dialog->AddToSubset(parent) != B_OK || !is_on(dialog, kWorkspaces))
		cannot_run("cannot add to the subset again");

	parent->PostMessage(kMsgWait);
	if (acquire_sem_etc(parent->fDisconnected, 1, B_RELATIVE_TIMEOUT, 5000000)
			!= B_OK)
		cannot_run("the parent does not wait");
	if (!dialog->Lock())
		cannot_run("cannot lock the dialog");
	dialog->fLink->SetTargetTeam(-1);

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");

	wait_until_windows_are_gone();
	release_sem(parent->fContinue);
	dialog->Unlock();
	wait_until_connected(dialog);

	report("the dialog of a waiting parent", is_on(dialog, kWorkspaces));
	report("a waiting parent",
		(uint32)atomic_get(&parent->fSeenWorkspaces) == kWorkspaces);

	atomic_set(&parent->fDone, 1);
	wait_until_connected(parent);
	report("both after waiting", is_on(parent, kWorkspaces)
		&& is_on(dialog, kWorkspaces));
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ReconnectSubsetTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	WaitingWindow* parent = new WaitingWindow;
	parent->Show();
	parent->Sync();
	BWindow* dialog = create_dialog(parent);

	reconnect(parent, dialog);
	if (!is_on(parent, kWorkspaces))
		cannot_run("the parent is on another workspace");
	report("the parent is back first", is_on(dialog, kWorkspaces));

	reconnect(dialog, parent);
	report("the dialog is back first", is_on(dialog, kWorkspaces));

	// If it had been sent twice, one would be left.
	if (dialog->RemoveFromSubset(parent) != B_OK)
		cannot_run("cannot remove from the subset");
	report("removed after a restart", is_on(dialog, 0));

	reconnect(parent, dialog);
	report("stays removed", is_on(dialog, 0));

	// Don't let the parent quit first: app_server keeps a pointer to it.
	BWindow* other = create_dialog(parent);
	if (other->Lock())
		other->Quit();
	reconnect(dialog, parent);
	report("a dialog has quit", is_on(dialog, 0));

	test_waiting_parent(parent, dialog);

	if (dialog->Lock())
		dialog->Quit();
	if (parent->Lock())
		parent->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
