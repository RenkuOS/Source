/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_late_reply_test.cpp
	\brief Tests that a late reply of a remote client is not used for the next
		request.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its
	client. app_server waits a second for the pen position after a string. The
	client gives another one for each string, and is too late once. Without the
	fix, all strings that follow get the position of the string before them.

	A client may also stop in the middle of a reply, until the window is closed.

	With --vm, the client also sends the wrong kind of reply when the screen is
	read. Without the fix, app_server then uses a deleted bitmap: use this only
	where it may crash.

	app_server never deletes a desktop: the empty one of this test listens on
	kPort until app_server is restarted. Repeating the test uses it again.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>

#define CLIENT_COMPILE
#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const char* const kPort = "10917";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const BPoint kWindowPosition(100, 100);
static const int32 kReadSize = 8;

static team_id sServer = -1;
static BWindow* sWindow;
static BView* sView;
static const sem_id sReplied = create_sem(0, "replied");
static volatile bigtime_t sDelay;
static volatile int32 sStrings;
static volatile int32 sReads;
static volatile bool sStall;
static bool sFailed;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (int32 i = 0; i < 300; i++, snooze(100000)) {
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(kFailed, "app_server has crashed");
	}
	finish(sFailed ? kFailed : kCannotRun, "timeout");
	return B_OK;
}


static void
receive(BNetEndpoint& endpoint, void* data, uint32 size)
{
	while (size > 0) {
		const int32 received = endpoint.Receive(data, size);
		if (received <= 0)
			finish(kCannotRun, "app_server closed the connection");
		data = (uint8*)data + received;
		size -= received;
	}
}


//!	Sends a reply. The request in \a data starts with the token.
static void
reply(BNetEndpoint& endpoint, uint16 code, const uint8* data,
	const void* result, uint32 resultSize)
{
	uint8 message[512];
	const uint32 size = kHeaderSize + sizeof(uint32) + resultSize;
	memcpy(message, &code, sizeof(code));
	memcpy(message + sizeof(code), &size, sizeof(size));
	memcpy(message + kHeaderSize, data, sizeof(uint32));
	memcpy(message + kHeaderSize + sizeof(uint32), result, resultSize);
	endpoint.Send(message, size);
}


static void
reply_position(BNetEndpoint& endpoint, const uint8* data)
{
	const BPoint position = kWindowPosition + BPoint(sStrings * 10, 20);
	reply(endpoint, RP_DRAW_STRING_RESULT, data, &position, sizeof(position));
}


//!	Each bitmap has another color.
static void
reply_bitmap(BNetEndpoint& endpoint, const uint8* data)
{
	struct {
		int32	width, height, bytesPerRow;
		uint32	colorSpace, flags, bitsLength;
		uint8	bits[kReadSize * kReadSize * 4];
	} bitmap = { kReadSize, kReadSize, kReadSize * 4, B_RGB32, 0,
		sizeof(bitmap.bits) };
	memset(bitmap.bits, sReads * 50, sizeof(bitmap.bits));
	reply(endpoint, RP_READ_BITMAP_RESULT, data, &bitmap, sizeof(bitmap));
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
	bool stalled = false;

	while (true) {
		uint16 code;
		uint32 size;
		receive(endpoint, &code, sizeof(code));
		receive(endpoint, &size, sizeof(size));
		size -= kHeaderSize;
		uint8* data = size < 64 * 1024 * 1024 ? (uint8*)malloc(size + 1) : NULL;
		if (data == NULL)
			finish(kCannotRun, "wrong length of a message");
		receive(endpoint, data, size);

		if (code == RP_DRAW_STRING) {
			sStrings++;
			if (stalled) {
				// The rest of the reply to a window that is closed by now.
				const BPoint position(kWindowPosition + BPoint(777, 20));
				endpoint.Send(&position, sizeof(position));
				snooze(100000);
				stalled = false;
			} else if (sStall) {
				const uint16 resultCode = RP_DRAW_STRING_RESULT;
				const uint32 resultSize = kHeaderSize + sizeof(uint32)
					+ sizeof(BPoint);
				endpoint.Send(&resultCode, sizeof(resultCode));
				endpoint.Send(&resultSize, sizeof(resultSize));
				endpoint.Send(data, sizeof(uint32));
				stalled = true;
				sStall = false;
				free(data);
				release_sem(sReplied);
				continue;
			}
			snooze(sDelay);
			reply_position(endpoint, data);
			release_sem(sReplied);
		} else if (code == RP_READ_BITMAP) {
			if (++sReads == 2)
				reply_position(endpoint, data);
			reply_bitmap(endpoint, data);
		}
		free(data);
	}
	return B_OK;
}


//!	Draws a string, and returns where app_server has the pen afterwards.
static float
draw()
{
	sWindow->Lock();
	sView->DrawString("Q", BPoint(5, 20));
	const float x = sView->PenLocation().x;
	sWindow->Unlock();
	return x;
}


//!	Opens a window without a title, which would also be drawn as a string.
static void
open_window()
{
	sWindow = new BWindow(BRect(0, 0, 199, 39).OffsetByCopy(kWindowPosition),
		"remote late reply", B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
		B_AVOID_FOCUS);
	sView = new BView(sWindow->Bounds(), "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	sWindow->AddChild(sView);
	sWindow->Show();
}


static void
check_string(const char* name)
{
	const float x = draw();
	if (acquire_sem_etc(sReplied, 1, B_RELATIVE_TIMEOUT, 5000000) != B_OK)
		finish(kFailed, "the client did not get a string");

	const bool passed = x == sStrings * 10;
	printf("%s: %s: pen at %g, the client replied %d\n",
		passed ? "ok" : "WRONG", name, x, (int)sStrings * 10);
	fflush(stdout);
	sFailed |= !passed;
}


static void
check_read(const char* name)
{
	BRect bounds(0, 0, kReadSize - 1, kReadSize - 1);
	BBitmap bitmap(bounds, B_RGB32);
	const status_t status = BScreen().ReadBitmap(&bitmap, false, &bounds);
	const int value = *(uint8*)bitmap.Bits();
	const bool passed = status == B_OK && value == sReads * 50;
	printf("%s: %s: %s, color %d, the client replied %d\n",
		passed ? "ok" : "WRONG", name, strerror(status), value,
		(int)sReads * 50);
	fflush(stdout);
	sFailed |= !passed;
}


int
main(int argc, char** argv)
{
	setenv("TARGET_SCREEN", kPort, 1);
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteLateReplyTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();

	open_window();

	// The window may not be visible at first.
	for (int32 i = 0; i < 20 && sStrings == 0; i++) {
		draw();
		acquire_sem_etc(sReplied, 1, B_RELATIVE_TIMEOUT, 500000);
	}
	if (sStrings == 0)
		finish(kCannotRun, "the client doesn't see the window drawn");
	check_string("a reply in time");

	sDelay = 1500000;
	if (draw() == sStrings * 10)
		finish(kCannotRun, "app_server has waited for the late reply");
	acquire_sem(sReplied);
	sDelay = 0;
	snooze(300000);
		// app_server has to get the reply before the next request

	check_string("the next string");
	check_string("the one after it");

	for (int32 i = 0; i < 8; i++) {
		sStall = true;
		draw();
		acquire_sem(sReplied);
		sWindow->Lock();
		sWindow->Quit();
		open_window();
		snooze(300000);
			// until the window is drawn, and the old one is deleted
		check_string("a new window, after half a reply to a closed one");
	}

	if (argc > 1 && strcmp(argv[1], "--vm") == 0) {
		check_read("reading the screen");
		check_read("reading it with a wrong reply before");
		check_read("reading it again");
	}

	sWindow->Lock();
	sWindow->Quit();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
