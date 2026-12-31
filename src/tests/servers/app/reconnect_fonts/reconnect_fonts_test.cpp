/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_fonts_test.cpp
	\brief Tests that programs get the fonts of a restarted app_server.

	The new app_server starts on the first workspace, whose scale, and so the
	size of the system fonts, may differ from what the programs know.

	Neither app_server nor the settings are touched. Instead, the test changes
	the size of its own copy of the plain font, and makes libbe believe that
	its app_server is gone. libbe then drops the connection and connects again.

	This tests libbe, not app_server. Nothing appears on screen, and other
	programs are not affected. It does not cover how windows scale, as that
	needs a restart with different scales.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Font.h>
#include <Message.h>
#include <OS.h>
#include <View.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private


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


class FontView : public BView {
public:
	FontView()
		:
		BView(BRect(0, 0, 99, 49), "view", B_FOLLOW_ALL, B_WILL_DRAW),
		fUpdates(0),
		fConnected(false)
	{
		SetFont(be_plain_font);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != B_FONTS_UPDATED) {
			BView::MessageReceived(message);
			return;
		}

		// only succeeds if app_server knows the window
		fConnected = Window()->SetFlags(Window()->Flags()) == B_OK;
		atomic_add(&fUpdates, 1);
	}

	int32	fUpdates;
	bool	fConnected;
};


//!	Pretends that the plain font had another size with the old app_server.
static void
reconnect(BWindow* window, float oldSize)
{
	const_cast<BFont*>(be_plain_font)->SetSize(oldSize);

	if (window != NULL) {
		if (!window->Lock())
			cannot_run("cannot lock the window");
		window->ChildAt(0)->SetFont(be_plain_font);
		window->fLink->SetTargetTeam(-1);
		window->Unlock();
	}

	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ReconnectFontsTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	const float size = be_plain_font->Size();

	reconnect(NULL, size * 2);
	report("the font without a window", be_plain_font->Size() == size);
	const_cast<BFont*>(be_plain_font)->SetSize(size);

	// Runs, but stays hidden
	BWindow* window = new BWindow(BRect(100, 100, 199, 149), "fonts",
		B_TITLED_WINDOW, B_AVOID_FOCUS);
	FontView* view = new FontView;
	window->AddChild(view);
	window->Hide();
	window->Show();

	reconnect(window, size * 2);
	report("the font with a window", be_plain_font->Size() == size);

	for (int i = 0; i < 100 && atomic_get(&view->fUpdates) == 0; i++)
		snooze(50000);
	report("the window is told", atomic_get(&view->fUpdates) == 1);

	if (!window->Lock())
		cannot_run("cannot lock the window");
	report("the window is connected by then", view->fConnected);
	BFont font;
	view->GetFont(&font);
	report("the font of its view", font.Size() == size);
	window->Unlock();

	// Nothing has changed this time, so nobody needs to know.
	const int32 updates = atomic_get(&view->fUpdates);
	reconnect(window, be_plain_font->Size());
	snooze(500000);
	report("the window is not told without a change",
		atomic_get(&view->fUpdates) == updates);

	if (window->Lock())
		window->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
