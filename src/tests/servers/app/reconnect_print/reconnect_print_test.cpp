/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_print_test.cpp
	\brief Tests that an application reconnects to app_server while it waits
		for the page setup of print_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone, and sends the message about a new one from another
	team, as the registrar does. BPrintJob::ConfigPage() blocks the
	application's thread meanwhile, first before Run(), then in ReadyToRun().

	This tests libbe. The test takes the place of print_server by defining the
	function that libbe finds it with. Nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <PrintJob.h>
#include <String.h>

#include <ApplicationPrivate.h>
#include <MessengerPrivate.h>
#include <PortLink.h>
#include <pr_server.h>
#include <RosterPrivate.h>
#include <TokenSpace.h>


static const uint32 kMsgPanelDone = 'pndn';

static const char* sProgram;
static BMessenger sPrintServer;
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


namespace BPrivate {

// The same as in libbe's PrintJob.cpp, where this one is used instead
class PrintServerMessenger {
public:
	static	status_t			GetPrintServerMessenger(BMessenger& messenger);
};


status_t
PrintServerMessenger::GetPrintServerMessenger(BMessenger& messenger)
{
	messenger = sPrintServer;
	return B_OK;
}

}	// namespace BPrivate


//!	Answers a setup request only when told to, as if a panel was open.
class PrintServer : public BLooper {
public:
	PrintServer()
		:
		BLooper("print server"),
		fRequest(NULL)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case PSRV_SHOW_PAGE_SETUP:
				fRequest = DetachCurrentMessage();
				break;
			case kMsgPanelDone:
			{
				if (fRequest == NULL)
					cannot_run("libbe did not ask for the page setup");
				BMessage reply('okok');
				reply.AddRect(PSRV_FIELD_PAPER_RECT, BRect(0, 0, 595, 842));
				fRequest->SendReply(&reply);
				delete fRequest;
				fRequest = NULL;
				break;
			}
			default:
				BLooper::MessageReceived(message);
		}
	}

private:
	BMessage*	fRequest;
};


/*!	Pretends that app_server was restarted while the page setup is open, and
	closes that. Returns whether the application was connected again before.
*/
static status_t
restart_and_close(void*)
{
	snooze(500000);
	BApplication::Private::ServerLink()->SetTargetTeam(-1);

	BString command;
	command.SetToFormat("\"%s\" --notify %d %d", sProgram, (int)getpid(),
		(int)BMessenger::Private(be_app_messenger).Port());
	if (system(command.String()) != 0)
		cannot_run("cannot send the message");

	bool connected = false;
	for (int i = 0; i < 100 && !connected; i++) {
		snooze(50000);
		connected = BApplication::Private::ServerLink()->TargetTeam() >= 0;
	}

	sPrintServer.SendMessage(kMsgPanelDone);
	return connected ? 1 : 0;
}


static void
test_page_setup(const char* name)
{
	printf("%s:\n", name);
	thread_id thread = spawn_thread(restart_and_close, "restart",
		B_NORMAL_PRIORITY, NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		cannot_run("cannot start a thread");

	BPrintJob job("test");
	status_t result = job.ConfigPage();

	status_t connected = 0;
	wait_for_thread(thread, &connected);
	report("the application reconnects while the panel is open",
		connected == 1);
	report("the settings arrive",
		result == B_OK && job.PaperRect() == BRect(0, 0, 595, 842));
}


class TestApp : public BApplication {
public:
	TestApp(status_t* status)
		:
		BApplication("application/x-vnd.Renku-ReconnectPrintTest", status)
	{
	}

	virtual void ReadyToRun()
	{
		test_page_setup("page setup in ReadyToRun()");
		PostMessage(B_QUIT_REQUESTED);
	}
};


//!	Runs in a team of its own.
static int
notify(team_id team, port_id port)
{
	BMessenger messenger;
	BMessenger::Private(messenger).SetTo(team, port, B_PREFERRED_TOKEN);
	return messenger.SendMessage(kMsgAppServerStarted) == B_OK ? 0 : 1;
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

	PrintServer* server = new PrintServer;
	server->Run();
	sPrintServer = BMessenger(server);

	test_page_setup("page setup before Run()");
	app.Run();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
