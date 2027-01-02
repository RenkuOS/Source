/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_screen_bounds_test.cpp
	\brief Tests that a remote desktop's size doesn't confine the local mouse.

	The test is the client of a remote desktop (TARGET_SCREEN) with a small
	screen. The input_server keeps the mouse within the bounds app_server sent,
	and app_server uses the position as it is. Without the fix, these are the
	client's bounds, and the mouse can't get to the lower right anymore. The
	client takes the local screen's size at the end, which makes up for that.

	The test runs itself on the remote desktop, with the size to wait for.

	app_server never deletes a desktop: the empty one of this test listens on
	kPort until app_server is restarted. Repeating the test uses it again.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <InterfaceDefs.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <Screen.h>
#include <WindowScreen.h>

#include <AppServerLink.h>
#include <PrivateScreen.h>

#define CLIENT_COMPILE
#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const char* const kSignature
	= "application/x-vnd.Renku-RemoteScreenBoundsTest";
static const char* const kPort = "10914";
static const uint8 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const int32 kWidth = 320;
static const int32 kHeight = 240;

static const char* sPath;
static team_id sServer = -1;
static volatile int sFailResult = kCannotRun;
static BNetEndpoint* sClient;
static sem_id sConnected;
static volatile bool sRestoreBounds;
static int32 sLocalWidth, sLocalHeight;
static BPoint sCorner, sOldPosition;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
quit(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


/*!	Lets the client send its size, and waits until the remote desktop has it.
	With a width of 0, it only waits until there is a remote desktop.
*/
static bool
set_remote_size(int32 width, int32 height)
{
	if (width > 0) {
		uint8 message[kHeaderSize + 2 * sizeof(int32)]
			= { RP_UPDATE_DISPLAY_MODE, 0, sizeof(message) };
		memcpy(message + kHeaderSize, &width, sizeof(width));
		memcpy(message + kHeaderSize + sizeof(width), &height, sizeof(height));
		sClient->Send(message, sizeof(message));
	}

	char command[B_PATH_NAME_LENGTH + 64];
	snprintf(command, sizeof(command), "TARGET_SCREEN=%s '%s' %d %d", kPort,
		sPath, (int)width, (int)height);
	return system(command) == 0;
}


//!	The program on the remote desktop. Returns its exit code.
static int
wait_for_size(int32 width, int32 height)
{
	alarm(10);
	status_t status;
	BApplication app(kSignature, &status);
	if (status != B_OK)
		return 1;
	while (width > 0 && BScreen().Frame() != BRect(0, 0, width - 1, height - 1))
		snooze(50000);

	// This waits for the lock that app_server holds until it has told everyone
	// about the new size.
	BScreen().DesktopColor();
	return 0;
}


static status_t
watchdog(void*)
{
	for (int32 i = 0; i < 450; i++) {
		snooze(100000);
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			quit(sFailResult, "app_server has crashed");
	}
	if (sRestoreBounds)
		set_remote_size(sLocalWidth, sLocalHeight);
	quit(sFailResult, "timeout");
	return B_OK;
}


/*!	Connects and drops what app_server sends. This has to run before the desktop
	is created, as app_server waits for the client when it has too much to send.
*/
static status_t
client(void*)
{
	while (sClient->Connect("127.0.0.1", atoi(kPort)) != B_OK)
		snooze(50000);
	const uint8 init[] = { RP_INIT_CONNECTION, 0, kHeaderSize, 0, 0, 0 };
	sClient->Send(init, sizeof(init));
	release_sem(sConnected);

	uint8 buffer[4096];
	while (sClient->Receive(buffer, sizeof(buffer)) > 0)
		;
	return B_OK;
}


//!	Returns where the local mouse is then, or after 3 seconds.
static BPoint
move_mouse(BPoint where)
{
	set_mouse_position((int32)where.x, (int32)where.y);
	BPoint position;
	for (int32 i = 0; i < 60; i++) {
		if (get_mouse(&position, NULL) == B_OK && position == where)
			break;
		snooze(50000);
	}
	return position;
}


static void
finish(int result, const char* reason)
{
	if (sRestoreBounds && (!set_remote_size(sLocalWidth, sLocalHeight)
			|| move_mouse(sCorner) != sCorner))
		printf("WARNING: the local mouse may still be confined\n");
	move_mouse(sOldPosition);
	quit(result, reason);
}


int
main(int argc, char** argv)
{
	if (argc == 3)
		return wait_for_size(atoi(argv[1]), atoi(argv[2]));

	sPath = argv[0];
	sClient = new BNetEndpoint;
	sConnected = create_sem(0, "connected");
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	unsetenv("TARGET_SCREEN");
	status_t status;
	BApplication app(kSignature, &status);
	if (status != B_OK)
		quit(kCannotRun, "cannot connect to app_server");
	sServer = BPrivate::AppServerLink().TargetTeam();

	const BRect frame = BScreen().Frame();
	sLocalWidth = frame.IntegerWidth() + 1;
	sLocalHeight = frame.IntegerHeight() + 1;
	int32 rotation = -1;
	BPrivate::BPrivateScreen* screen
		= BPrivate::BPrivateScreen::Get(B_MAIN_SCREEN_ID.id);
	if (screen != NULL)
		screen->GetRotation(&rotation);
	if (sLocalWidth < 2 * kWidth || sLocalHeight < 2 * kHeight || rotation != 0)
		quit(kCannotRun, "the local screen is too small or rotated");

	// Not in the very corner, which may start the screen saver.
	sCorner = BPoint(frame.right - 100, frame.bottom - 100);
	if (get_mouse(&sOldPosition, NULL) != B_OK)
		quit(kCannotRun, "cannot get the position of the mouse");
	if (move_mouse(sCorner) != sCorner)
		finish(kCannotRun, "the local mouse can't be moved");

	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));
	if (!set_remote_size(0, 0)
		|| acquire_sem_etc(sConnected, 1, B_RELATIVE_TIMEOUT, 5000000) != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sRestoreBounds = true;
	if (!set_remote_size(kWidth, kHeight))
		finish(kCannotRun, "the remote desktop doesn't get the client's size");
	sFailResult = kFailed;

	// Leave the corner first, to notice when the mouse gets there.
	const BPoint start(100, 100);
	if (move_mouse(start) != start)
		finish(kCannotRun, "something else moves the local mouse");
	const BPoint position = move_mouse(sCorner);
	if (position == sCorner)
		finish(kPassed, "the remote screen doesn't confine the local mouse");

	printf("WRONG: the mouse is at (%g, %g) instead of (%g, %g)\n", position.x,
		position.y, sCorner.x, sCorner.y);
	if (position != BPoint(kWidth - 1, kHeight - 1))
		finish(kCannotRun, "something else moves the local mouse");
	finish(kFailed, "the remote screen confines the local mouse");
}
