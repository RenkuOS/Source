/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_clipping_test.cpp
	\brief Tests that a clipping region outlasts a restart of app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone. It then drops the connection and connects again, and so
	does the window.

	This tests libbe, not app_server. One small window shows up for a moment,
	as only visible views have a clipping region.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Message.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private


enum {
	kNoClipping,
	kSetOnce,
	kReplaced,
	kReset,
	kPopped,
	kRecorded,

	kViewCount
};

static const char* const kNames[kViewCount] = {
	"no clipping region",
	"set once",
	"set again after the view was removed and added",
	"reset after the view was removed and added",
	"set before and in a pushed state",
	"set, and reset while recording a picture"
};

static const float kSize = 30;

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


//!	Connects this program and \a window to app_server again.
static void
reconnect(BWindow* window)
{
	if (!window->Lock())
		cannot_run("cannot lock the window");
	window->fLink->SetTargetTeam(-1);
	window->Unlock();

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");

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
	cannot_run("the window did not connect again");
}


static bool
has_clipping(BView* view, const BRegion& expected)
{
	BRegion region;
	view->GetClippingRegion(&region);
	return region == expected;
}


/*!	Gives app_server up to 5 s, as it needs a moment to show views that were
	just added. The window must be locked, but is unlocked in between.
*/
static bool
gets_clipping(BWindow* window, BView* view, const BRegion& expected)
{
	for (int i = 0; i < 100; i++) {
		if (has_clipping(view, expected))
			return true;
		window->Unlock();
		snooze(50000);
		if (!window->Lock())
			cannot_run("cannot lock the window");
	}
	return false;
}


//!	Waits until all of the window can be seen, and returns with it locked.
static void
wait_until_visible(BWindow* window, BView* view)
{
	for (int i = 0; i < 100; i++) {
		if (!window->Lock())
			cannot_run("cannot lock the window");
		if (has_clipping(view, BRegion(view->Bounds())))
			return;
		window->Unlock();
		snooze(50000);
	}
	cannot_run("the window is not visible");
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ReconnectClippingTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	BWindow* window = new BWindow(
		BRect(100, 100, 99 + kViewCount * kSize, 99 + kSize), "clipping",
		B_BORDERED_WINDOW, B_AVOID_FOCUS);
	BView* views[kViewCount];
	for (int i = 0; i < kViewCount; i++) {
		views[i] = new BView(BRect(i * kSize, 0, (i + 1) * kSize - 1,
			kSize - 1), kNames[i], B_FOLLOW_NONE, 0);
		window->AddChild(views[i]);
	}
	window->Show();
	wait_until_visible(window, views[kNoClipping]);

	const BRegion all(views[kNoClipping]->Bounds());
	BRegion first(BRect(2, 2, 9, 9));
	first.Include(BRect(15, 15, 20, 25));
	BRegion second(BRect(5, 5, 14, 12));

	BRegion expected[kViewCount];
	expected[kNoClipping] = all;
	expected[kSetOnce] = first;
	expected[kReplaced] = second;
	expected[kReset] = all;
	expected[kPopped] = first;
	expected[kRecorded] = first;

	views[kSetOnce]->ConstrainClippingRegion(&first);

	for (int i = kReplaced; i <= kReset; i++) {
		views[i]->ConstrainClippingRegion(&first);
		views[i]->RemoveSelf();
		window->AddChild(views[i]);
	}
	views[kReplaced]->ConstrainClippingRegion(&second);
	views[kReset]->ConstrainClippingRegion(NULL);

	views[kPopped]->ConstrainClippingRegion(&first);
	views[kPopped]->PushState();
	views[kPopped]->ConstrainClippingRegion(&second);
	views[kPopped]->PopState();

	views[kRecorded]->ConstrainClippingRegion(&first);
	views[kRecorded]->BeginPicture(new BPicture);
	views[kRecorded]->ConstrainClippingRegion(NULL);
	delete views[kRecorded]->EndPicture();

	for (int i = 0; i < kViewCount; i++) {
		if (!gets_clipping(window, views[i], expected[i])) {
			BRegion region;
			views[i]->GetClippingRegion(&region);
			printf("%s: ", kNames[i]);
			region.PrintToStream();
			cannot_run("wrong clipping region even before the restart");
		}
	}
	window->Unlock();

	reconnect(window);
	wait_until_visible(window, views[kNoClipping]);
	for (int i = 0; i < kViewCount; i++)
		report(kNames[i], has_clipping(views[i], expected[i]));

	// A pushed state has no clipping region of its own.
	BView* view = views[kSetOnce];
	view->PushState();
	view->RemoveSelf();
	window->AddChild(view);
	report("a view removed in a pushed state",
		gets_clipping(window, view, all));

	window->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
