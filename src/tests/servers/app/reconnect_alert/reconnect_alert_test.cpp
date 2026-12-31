/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_alert_test.cpp
	\brief Tests that an alert the application waits for outlasts a restart of
		app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone, and sends the message about a new one from another
	team, as the registrar does. BAlert::Go() blocks the application's thread
	meanwhile, first before Run(), then in ReadyToRun().

	This tests libbe, not app_server. Two alerts show up, one after the other,
	and close by themselves: at once with the fix, after 5 seconds without.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Button.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <String.h>

#include <ApplicationPrivate.h>
#include <MessengerPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>
#include <TokenSpace.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private

#include <Alert.h>


static const uint32 kMsgBefore = 'befo';
static const uint32 kMsgAfter = 'aftr';

static const char* sProgram;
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


/*!	Pretends that app_server was restarted while \a data, an alert, is open,
	and closes the alert. Returns whether it was connected again before that.
*/
static status_t
restart_and_close(void* data)
{
	BAlert* alert = (BAlert*)data;

	// It is locked until it is shown.
	if (!alert->Lock())
		cannot_run("cannot lock the alert");
	alert->fLink->SetTargetTeam(-1);
	BApplication::Private::ServerLink()->SetTargetTeam(-1);
	alert->Unlock();

	BString command;
	command.SetToFormat("\"%s\" --notify %d %d", sProgram, (int)getpid(),
		(int)BMessenger::Private(be_app_messenger).Port());
	if (system(command.String()) != 0)
		cannot_run("cannot send the messages");

	bool connected = false;
	for (int i = 0; i < 100 && !connected; i++) {
		snooze(50000);
		if (!alert->Lock())
			cannot_run("the alert is gone");
		connected = alert->fLink->TargetTeam() >= 0
			&& alert->Workspaces() != 0;
		alert->Unlock();
	}

	if (alert->Lock()) {
		alert->ButtonAt(0)->Invoke();
		alert->Unlock();
	}
	return connected ? 1 : 0;
}


class TestApp : public BApplication {
public:
	TestApp(status_t* status)
		:
		BApplication("application/x-vnd.Renku-ReconnectAlertTest", status),
		fAlertOpen(false),
		fInOrder(true),
		fReceived(0)
	{
	}

	void TestAlert(const char* name)
	{
		BAlert* alert = new BAlert("reconnect", "Test", "OK");
		alert->SetFlags(alert->Flags() | B_AVOID_FOCUS);
		thread_id thread = spawn_thread(restart_and_close, "restart",
			B_NORMAL_PRIORITY, alert);
		if (thread < 0 || resume_thread(thread) != B_OK)
			cannot_run("cannot start a thread");

		fAlertOpen = true;
		alert->Go();
		fAlertOpen = false;

		status_t connected = 0;
		wait_for_thread(thread, &connected);
		report(name, connected == 1);
	}

	virtual void ReadyToRun()
	{
		TestAlert("an alert in ReadyToRun()");
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgBefore && message->what != kMsgAfter) {
			BApplication::MessageReceived(message);
			return;
		}

		if (fAlertOpen
			|| message->what != (fReceived % 2 == 0 ? kMsgBefore : kMsgAfter))
			fInOrder = false;
		if (++fReceived == 4) {
			report("other messages come later, in their order", fInOrder);
			PostMessage(B_QUIT_REQUESTED);
		}
	}

private:
	bool	fAlertOpen;
	bool	fInOrder;
	int32	fReceived;
};


//!	Runs in a team of its own.
static int
notify(team_id team, port_id port)
{
	BMessenger messenger;
	BMessenger::Private(messenger).SetTo(team, port, B_PREFERRED_TOKEN);
	if (messenger.SendMessage(kMsgBefore) != B_OK
		|| messenger.SendMessage(kMsgAppServerStarted) != B_OK
		|| messenger.SendMessage(kMsgAfter) != B_OK)
		return 1;
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc == 4 && strcmp(argv[1], "--notify") == 0)
		return notify(atoi(argv[2]), atoi(argv[3]));
	sProgram = argv[0];

	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	TestApp app(&status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	app.TestAlert("an alert before Run()");
	app.Run();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
