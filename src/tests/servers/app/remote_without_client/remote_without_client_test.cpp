/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_without_client_test.cpp
	\brief Tests that programs on a remote desktop run while there is no client.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its
	clients. It draws more than app_server can buffer before there is a client,
	and again when one stops reading and then goes away. Both must end in time.
	The client that comes next must get the whole state and a full redraw.

	Without the fix, app_server waits for the first client. The test then
	connects one before it exits, so that app_server doesn't wait forever.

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

static const char* const kPort = "10918";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const BRect kFrame(100, 100, 199, 199);
static const rgb_color kColor = { 200, 30, 60, 255 };
static const float kFontSize = 31;
// Big, as app_server may also limit the local mouse pointer to it.
static const int32 kScreenSize[] = { 1920, 1080 };
static const bigtime_t kTimeLimit = 10000000;

static team_id sServer = -1;
static const char* volatile sStep;
static volatile bigtime_t sDeadline;
static bool sFailed;
static volatile bool sViewDrawn;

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
static volatile bool sDrawn, sBackgroundDrawn;
static volatile bool sSilent, sDisconnect;


static status_t client(void*);


static thread_id
start(thread_func function)
{
	thread_id thread = spawn_thread(function, "remote without client",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(thread);
	return thread;
}


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s: %s\n", names[result], sStep, reason);
	fflush(stdout);
	_exit(result);
}


static void
begin_step(const char* name)
{
	sStep = name;
	sDeadline = system_time() + kTimeLimit;
}


static status_t
watchdog(void*)
{
	while (system_time() < sDeadline) {
		snooze(100000);
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(kFailed, "app_server has crashed");
	}

	// The main thread may go on once there is a client.
	printf("FAIL: %s: timeout\n", sStep);
	fflush(stdout);
	sDisconnect = sSilent = false;
	start(client);
	snooze(2000000);
	_exit(kFailed);
	return B_OK;
}


static void
check(const char* name, bool passed)
{
	printf("%s: %s: %s\n", passed ? "ok" : "WRONG", sStep, name);
	fflush(stdout);
	sFailed |= !passed;
}


static bool
receive(BNetEndpoint& endpoint, void* data, uint32 size)
{
	while (size > 0) {
		if (sDisconnect)
			return false;
		if (sSilent) {
			snooze(10000);
			continue;
		}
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
handle_message(BNetEndpoint& endpoint, uint16 code, const uint8* data)
{
	if (code == RP_INIT_CONNECTION) {
		// app_server draws everything when it gets the screen size.
		uint8 mode[kHeaderSize + sizeof(kScreenSize)]
			= { RP_UPDATE_DISPLAY_MODE, 0, sizeof(mode) };
		memcpy(mode + kHeaderSize, kScreenSize, sizeof(kScreenSize));
		endpoint.Send(mode, sizeof(mode));
		return;
	}
	if (code == RP_FILL_REGION_COLOR_NO_CLIPPING) {
		int32 count;
		memcpy(&count, data, sizeof(count));
		data += sizeof(count);
		for (; count > 0; count--, data += sizeof(BRect)) {
			BRect rect;
			memcpy((void*)&rect, data, sizeof(rect));
			if (rect.Contains(BPoint(kScreenSize[0] - 2, kScreenSize[1] - 2)))
				sBackgroundDrawn = true;
		}
		return;
	}

	uint32 token;
	memcpy(&token, data, sizeof(token));
	data += sizeof(token);
	State& state = sStates[token % 64];

	switch (code) {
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
			if (!sDrawn)
				sAtFirstDrawing = state;
			sDrawn = true;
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
			finish(kFailed, "a client got a broken message");
		// handle_message() may read more than a short message has.
		uint8* data = (uint8*)calloc(size + 32, 1);
		if (receive(endpoint, data, size))
			handle_message(endpoint, code, data);
		free(data);
	}
	return B_OK;
}


static status_t
disconnect_later(void*)
{
	snooze(1000000);
	sDisconnect = true;
	return B_OK;
}


struct TestView : BView {
	TestView(BRect frame)
		:
		BView(frame, "view", B_FOLLOW_NONE, B_WILL_DRAW)
	{
		SetHighColor(kColor);
		SetFontSize(kFontSize);
	}

	virtual void Draw(BRect updateRect)
	{
		StrokeRect(BRect(20, 20, 79, 79));
		sViewDrawn = true;
	}
};


/*!	Draws about 800 KB. For each string, app_server would wait a second for a
	reply if it didn't notice that there is no client.
*/
static void
draw_much(BView* view)
{
	// Until the first update, app_server ignores all drawing.
	while (!sViewDrawn)
		snooze(10000);

	const bigtime_t begin = system_time();
	view->LockLooper();
	for (int32 i = 0; i < 30000; i++)
		view->StrokeRect(BRect(20, 20, 79, 79));
	for (int32 i = 0; i < 20; i++)
		view->DrawString("Q", BPoint(20, 90));
	view->Sync();
	view->UnlockLooper();
	printf("ok: %s: took %d ms\n", sStep,
		(int)((system_time() - begin) / 1000));
	fflush(stdout);
}


static thread_id
check_new_client()
{
	memset((void*)sStates, 0, sizeof(sStates));
	memset((void*)&sAtFirstDrawing, 0, sizeof(sAtFirstDrawing));
	sDrawn = sBackgroundDrawn = sDisconnect = sSilent = false;
	const thread_id thread = start(client);
	for (int32 i = 0; i < 160 && !(sDrawn && sBackgroundDrawn); i++)
		snooze(50000);

	const State& state = sAtFirstDrawing;
	check("the background is drawn", sBackgroundDrawn);
	check("the window is drawn", sDrawn);
	check("the state is created", state.created > 0);
	check("the color is sent", state.color == kColor);
	check("the font is sent", state.fontSize == kFontSize);
	check("the clipping region is sent",
		state.clipCount == 1 && state.clip == kFrame);
	return thread;
}


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);
	begin_step("no client yet");
	start(watchdog);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteWithoutClientTest",
		&status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();

	BWindow* window = new BWindow(kFrame, "remote without client",
		B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* view = new TestView(window->Bounds());
	window->AddChild(view);
	window->Show();
	draw_much(view);

	begin_step("first client");
	const thread_id thread = check_new_client();

	begin_step("client goes away");
	sSilent = true;
	start(disconnect_later);
	draw_much(view);
	wait_for_thread(thread, &status);

	begin_step("second client");
	check_new_client();

	begin_step("result");
	window->Lock();
	window->Quit();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
