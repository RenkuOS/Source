/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_new_client_state_test.cpp
	\brief Tests that a new client of a remote desktop gets the drawing state.

	The test is a program on a remote desktop (TARGET_SCREEN) and its clients,
	one after the other. It draws the same for both, in a window without a
	border, as a decorator would change the state. The second client must get
	the state before it has to draw. Without the fix, it gets none of it.

	The desktop listens on kPort until app_server is restarted, as it is never
	deleted. Repeating the test uses it again.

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

static const char* const kPort = "10915";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const BRect kFrame(100, 100, 199, 199);
static const rgb_color kColor = { 200, 30, 60, 255 };
static const float kFontSize = 31;

static team_id sServer = -1;
static bool sFailed;

//!	What the client was told about a drawing engine.
struct State {
	int32		created;
	rgb_color	color;
	float		fontSize;
	int32		clipCount;
	BRect		clip;
};

// By token. There are only two or three engines, with tokens close together.
static State sStates[64];
static State sAtFirstDrawing;
static volatile int32 sCreated, sDrawings;
static volatile bool sDisconnect;
static const sem_id sWelcome = create_sem(0, "welcome");
static const sem_id sDrawn = create_sem(0, "drawn");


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
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(kFailed, "app_server has crashed");
	}
	finish(kCannotRun, "timeout");
	return B_OK;
}


static void
check(const char* name, bool passed)
{
	printf("%s: %s\n", passed ? "ok" : "WRONG", name);
	sFailed |= !passed;
}


static bool
receive(BNetEndpoint& endpoint, void* data, uint32 size)
{
	while (size > 0) {
		if (sDisconnect)
			return false;
		if (!endpoint.IsDataPending(100000))
			continue;
		const int32 received = endpoint.Receive(data, size);
		if (received <= 0)
			return false;
		data = (uint8*)data + received;
		size -= received;
	}
	return true;
}


static void
handle_message(uint16 code, const uint8* data)
{
	uint32 token;
	memcpy(&token, data, sizeof(token));
	data += sizeof(token);
	State& state = sStates[token % 64];

	switch (code) {
		case RP_INIT_CONNECTION:
			memset((void*)sStates, 0, sizeof(sStates));
			sDrawings = 0;
			release_sem(sWelcome);
			break;
		case RP_CREATE_STATE:
			state.created++;
			break;
		case RP_SET_HIGH_COLOR:
			memcpy((void*)&state.color, data, sizeof(rgb_color));
			break;
		case RP_SET_FONT:
			// See RemoteMessage::AddFont() for what is before the size.
			memcpy(&state.fontSize, data + 19, sizeof(state.fontSize));
			break;
		case RP_CONSTRAIN_CLIPPING_REGION:
			memcpy(&state.clipCount, data, sizeof(int32));
			memcpy((void*)&state.clip, data + sizeof(int32), sizeof(BRect));
			break;
		case RP_STROKE_RECT:
			// Only our view does this.
			if (sDrawings == 0)
				sAtFirstDrawing = state;
			sCreated = state.created;
			sDrawings++;
			release_sem(sDrawn);
			break;
	}
}


static status_t
client(void*)
{
	BNetEndpoint endpoint;
	while (endpoint.Connect("127.0.0.1", atoi(kPort)) != B_OK)
		snooze(50000);
	const uint8 init[] = { RP_INIT_CONNECTION, 0, kHeaderSize, 0, 0, 0 };
	endpoint.Send(init, sizeof(init));
	uint16 code;
	uint32 size;
	while (receive(endpoint, &code, 2) && receive(endpoint, &size, 4)) {
		size -= kHeaderSize;
		if (size > 16 * 1024 * 1024)
			finish(kCannotRun, "a client got a broken message");
		// handle_message() may read more than a short message has.
		uint8* data = (uint8*)calloc(size + 32, 1);
		if (receive(endpoint, data, size))
			handle_message(code, data);
		free(data);
	}
	return B_OK;
}


/*!	Draws until the client has seen it twice. Real clients cause drawing by setting
	the display mode, but this may also limit the local mouse pointer.
*/
static void
draw_twice(BView* view)
{
	for (int32 i = 0; i < 20 && sDrawings < 2; i++) {
		view->LockLooper();
		view->StrokeRect(BRect(20, 20, 79, 79));
		view->Sync();
		view->UnlockLooper();
		acquire_sem_etc(sDrawn, 1, B_RELATIVE_TIMEOUT, 500000);
	}
	if (sDrawings < 2)
		finish(kCannotRun, "the client doesn't see the window drawn");
}


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	// The client has to run before the desktop is created, as app_server waits
	// for it when it has too much to send.
	thread_id first = spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL);
	resume_thread(first);

	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteStateTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();

	acquire_sem(sWelcome);
	BWindow* window = new BWindow(kFrame, "remote state",
		B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* view = new BView(window->Bounds(), "view", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetHighColor(kColor);
	view->SetFontSize(kFontSize);
	window->AddChild(view);
	window->Show();
	draw_twice(view);
	check("the state is created once", sCreated == 1);
	sDisconnect = true;
	wait_for_thread(first, &status);
	sDisconnect = false;

	// app_server takes a moment to notice that the first one is gone.
	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));
	acquire_sem(sWelcome);
	draw_twice(view);
	const State& state = sAtFirstDrawing;
	printf("at the first drawing: red %d, font size %g, %d clipping rects\n",
		state.color.red, state.fontSize, (int)state.clipCount);
	check("a new client gets the color", state.color == kColor);
	check("a new client gets the font", state.fontSize == kFontSize);
	check("a new client gets the clipping region",
		state.clipCount == 1 && state.clip == kFrame);
	check("the state is not sent again", sCreated <= 1);

	window->Lock();
	window->Quit();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
