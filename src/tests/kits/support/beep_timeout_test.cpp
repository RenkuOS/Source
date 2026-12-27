/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that beep() and add_system_beep_event() give up on a media server
	that never replies.

	The program stands in for the server: it registers with the server's
	signature, as a BServer so that it needs no app_server, and keeps every
	message that waits for a reply without answering it. Quit the real
	server first (launch_roster stop x-vnd.haiku-media_server).

	Usage: beep_timeout_test [--media-server]
	By default it stands in for media_addon_server and calls beep(); with
	--media-server it stands in for media_server and calls
	add_system_beep_event().
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Beep.h>
#include <List.h>
#include <OS.h>
#include <Roster.h>
#include <Server.h>


static const char* kAddOnServerSignature = "application/x-vnd.Be.addon-host";
static const char* kMediaServerSignature = "application/x-vnd.Be.media-server";
static const bigtime_t kGiveUpAfter = 20000000;

static bool sMediaServer = false;
static status_t sBeepResult;


class SilentServer : public BServer {
public:
	SilentServer(const char* signature, status_t* error)
		:
		BServer(signature, false, error)
	{
	}

	~SilentServer()
	{
		for (int32 i = 0; i < fHeld.CountItems(); i++)
			delete (BMessage*)fHeld.ItemAt(i);
	}

	virtual void ReadyToRun()
	{
		resume_thread(spawn_thread(&_Control, "control", B_NORMAL_PRIORITY,
			NULL));
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->IsSourceWaiting()) {
			// never reply
			fHeld.AddItem(DetachCurrentMessage());
			return;
		}
		BServer::MessageReceived(message);
	}

private:
	static status_t _Beep(void*)
	{
		sBeepResult = sMediaServer
			? add_system_beep_event("beep timeout test")
			: beep();
		return B_OK;
	}

	static status_t _Control(void*)
	{
		const char* call = sMediaServer ? "add_system_beep_event()" : "beep()";
		bigtime_t start = system_time();
		thread_id thread = spawn_thread(&_Beep, "beep", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(thread);

		status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
			kGiveUpAfter, NULL);
		bigtime_t waited = system_time() - start;
		if (status != B_OK) {
			printf("FAILED: %s still blocked after %" B_PRId64 " ms\n", call,
				waited / 1000);
			exit(1);
		}

		printf("%s returned \"%s\" after %" B_PRId64 " ms\n", call,
			strerror(sBeepResult), waited / 1000);
		bool passed = sBeepResult != B_OK;
		printf(passed ? "PASSED\n" : "FAILED: expected an error\n");
		exit(passed ? 0 : 1);
		return B_OK;
	}

	BList	fHeld;
};


int
main(int argc, char** argv)
{
	sMediaServer = argc > 1 && strcmp(argv[1], "--media-server") == 0;
	const char* signature = sMediaServer
		? kMediaServerSignature : kAddOnServerSignature;

	if (BRoster().IsRunning(signature)) {
		fprintf(stderr, "%s is running; quit it first.\n", signature);
		return 2;
	}

	status_t error;
	SilentServer server(signature, &error);
	if (error != B_OK) {
		fprintf(stderr, "could not register as %s: %s\n", signature,
			strerror(error));
		return 2;
	}
	server.Run();
	return 1;
}
