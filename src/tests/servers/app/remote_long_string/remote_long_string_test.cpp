/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_long_string_test.cpp
	\brief Tests the escapement deltas that a string has on a remote desktop.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its client.
	A string has one delta, which the client must get once per byte. Without the
	fix, all but the first one are what follows on the stack of app_server, which
	a long string reads past. So that one is only drawn if a short one was right.

	app_server never deletes a desktop: the empty one of this test listens on
	kPort until app_server is restarted. Repeating the test uses it again.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>

#define CLIENT_COMPILE
#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const char* const kPort = "10911";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const escapement_delta kDelta = { 3.25, 7.5 };

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static BWindow* sWindow;
static BView* sView;
static sem_id sReceived;
static volatile int32 sLength;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s: %s\n", names[result], sStep, reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (int32 i = 0; i < 400; i++) {
		snooze(100000);
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(sFailResult, "app_server has crashed");
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


static void
receive(BNetEndpoint& endpoint, void* data, size_t size)
{
	while (size > 0) {
		const int32 received = endpoint.Receive(data, size);
		if (received <= 0)
			finish(sFailResult, "app_server closed the connection");
		data = (uint8*)data + received;
		size -= received;
	}
}


//!	Looks for our string in a RP_DRAW_STRING message.
static void
check_string(const uint8* data, uint32 size)
{
	// token, point, length, string, whether there are deltas, the deltas
	const int32 length = sLength;
	int32 sentLength;
	memcpy(&sentLength, data + 12, sizeof(sentLength));
	if (sentLength != length || data[16] != 'Q')
		return;
	const uint8* deltas = data + 16 + length + 1;
	if (size != 17 + length + length * sizeof(kDelta))
		finish(sFailResult, "the message has a wrong size");

	for (int32 i = 0; i < length; i++) {
		escapement_delta delta;
		memcpy(&delta, deltas + i * sizeof(delta), sizeof(delta));
		if (memcmp(&delta, &kDelta, sizeof(delta)) != 0) {
			printf("WRONG: delta %d is (%g, %g) instead of (%g, %g)\n", (int)i,
				delta.nonspace, delta.space, kDelta.nonspace, kDelta.space);
			finish(kFailed, "app_server sent something else than the delta");
		}
	}
	release_sem(sReceived);
}


/*!	The client. It has to run before the desktop is created, as app_server waits
	for it when it has too much to send.
*/
static status_t
client(void*)
{
	BNetEndpoint endpoint;
	while (endpoint.Connect("127.0.0.1", atoi(kPort)) != B_OK)
		snooze(50000);
	const uint8 init[] = { RP_INIT_CONNECTION, 0, kHeaderSize, 0, 0, 0 };
	endpoint.Send(init, sizeof(init));

	while (true) {
		uint16 code;
		uint32 size;
		receive(endpoint, &code, sizeof(code));
		receive(endpoint, &size, sizeof(size));
		size -= kHeaderSize;
		uint8* data = size < 64 * 1024 * 1024 ? (uint8*)malloc(size + 1) : NULL;
		if (data == NULL)
			finish(sFailResult, "wrong length of a message");
		receive(endpoint, data, size);

		if (code == RP_DRAW_STRING) {
			check_string(data, size);

			// app_server waits for the new position of the pen.
			uint8 result[18] = { RP_DRAW_STRING_RESULT, 0, sizeof(result) };
			memcpy(result + kHeaderSize, data, sizeof(uint32));
			endpoint.Send(result, sizeof(result));
		}
		free(data);
	}
	return B_OK;
}


static void
check(const char* name, int32 length)
{
	sStep = name;
	char* string = (char*)malloc(length);
	memset(string, 'Q', length);
	sLength = length;
	while (acquire_sem_etc(sReceived, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
		;

	// The window may not be visible at first.
	status_t status = B_ERROR;
	for (int32 i = 0; i < 20 && status != B_OK; i++) {
		escapement_delta delta = kDelta;
		sWindow->Lock();
		sView->DrawString(string, length, BPoint(5, 20), &delta);
		sView->Sync();
		sWindow->Unlock();
		status = acquire_sem_etc(sReceived, 1, B_RELATIVE_TIMEOUT, 500000);
	}
	free(string);
	if (status != B_OK)
		finish(sFailResult, "the client did not get the string");

	printf("ok: %s\n", name);
	sFailResult = kFailed;
}


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);

	sReceived = create_sem(0, "string received");
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteLongStringTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();

	sWindow = new BWindow(BRect(100, 100, 299, 139), "remote string",
		B_BORDERED_WINDOW, B_AVOID_FOCUS);
	sView = new BView(sWindow->Bounds(), "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	sWindow->AddChild(sView);
	sWindow->Show();

	check("deltas of a short string", 8);
	check("deltas of a long string", 100000);

	sWindow->Lock();
	sWindow->Quit();
	sStep = "result";
	finish(kPassed, "all checks are done");
}
