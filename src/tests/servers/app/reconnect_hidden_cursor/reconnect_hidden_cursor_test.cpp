/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_hidden_cursor_test.cpp
	\brief Tests that HideCursor() outlasts a restart of app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone. It then drops the connection and connects again.

	This needs both the libbe and the app_server to be tested. The cursor of
	the whole desktop may flicker, but the test never leaves it hidden: this
	program has no window, so it must not hide the cursor when it reconnects.
	Have a look at the cursor during the pause of two seconds.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Message.h>
#include <OS.h>

#include <ApplicationPrivate.h>
#include <AppServerLink.h>
#include <PortLink.h>
#include <RosterPrivate.h>
#include <ServerProtocol.h>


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


static void
reconnect()
{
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
	BApplication app("application/x-vnd.Renku-ReconnectHiddenCursorTest",
		&status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	reconnect();
	report("a visible cursor stays visible", !app.IsCursorHidden());

	app.HideCursor();
	app.HideCursor();
	if (!app.IsCursorHidden())
		cannot_run("HideCursor() has no effect");
	{
		// Show it again behind the back of libbe, which still has to restore
		// that it is hidden.
		BPrivate::AppServerLink link;
		link.StartMessage(AS_SHOW_CURSOR);
		link.StartMessage(AS_SHOW_CURSOR);
		link.Flush();
	}
	if (app.IsCursorHidden())
		cannot_run("the cursor cannot be shown again");

	reconnect();
	report("a hidden cursor stays hidden", app.IsCursorHidden());
	printf("the cursor must be visible now, as this program isn't active\n");
	fflush(stdout);
	snooze(2000000);

	app.ShowCursor();
	report("it was hidden twice", app.IsCursorHidden());
	app.ShowCursor();
	report("it is visible after showing it twice", !app.IsCursorHidden());

	// One too many doesn't count.
	app.ShowCursor();
	reconnect();
	report("it stays visible", !app.IsCursorHidden());

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
