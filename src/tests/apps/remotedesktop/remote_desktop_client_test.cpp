/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_desktop_client_test.cpp
	\brief Tests what RemoteDesktop draws and which clicks it sends.

	The test is the server: it starts RemoteDesktop (its argument, or else the
	installed one), lets it draw figures with a gradient and reads a pixel of each
	back. Then its view gets a double click, which it must pass on as such.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GradientLinear.h>
#include <Messenger.h>
#include <NetEndpoint.h>
#include <View.h>
#include <image.h>

#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const bigtime_t kTimeout = 15000000;
	// generous, as the client may be loaded from a slow disk
static const uint32 kToken = 1;

//!	All contain (160, 100), and have only floats before the gradient.
static const struct figure {
	const char*	name;
	uint16		code;
	int32		count;
	float		geometry[10];
} kFigures[] = {
	{ "rectangle", RP_FILL_RECT_GRADIENT, 4, { 90, 60, 230, 180 } },
	{ "round rect", RP_FILL_ROUND_RECT_GRADIENT, 6, { 90, 60, 230, 180, 9, 9 } },
	{ "ellipse", RP_FILL_ELLIPSE_GRADIENT, 4, { 90, 60, 230, 180 } },
	{ "arc", RP_FILL_ARC_GRADIENT, 6, { 90, 60, 230, 180, 0, 360 } },
	{ "bezier", RP_FILL_BEZIER_GRADIENT, 8,
		{ 90, 180, 90, 20, 230, 20, 230, 180 } },
	{ "triangle", RP_FILL_TRIANGLE_GRADIENT, 10,
		{ 160, 60, 90, 180, 230, 180, 90, 60, 230, 180 } },
	{ "line", RP_STROKE_LINE_GRADIENT, 4, { 90, 100, 230, 100 } }
};

static team_id sClient = -1;
static BNetEndpoint* sEndpoint;
static StreamingRingBuffer* sBuffer;
static uint8 sData[64];
static int32 sFinished = 0;
static volatile int sFailResult = kCannotRun;


//!	Ends the client and the test. The first thread that gets here decides.
static void
finish(int result, const char* reason)
{
	while (atomic_add(&sFinished, 1) != 0)
		snooze(1000000);
	if (sClient >= 0)
		kill_team(sClient);
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (int32 i = 0; i < 500; i++) {
		snooze(100000);
		// debug_server may keep a crashed client in a debugger.
		team_info info;
		if (get_team_info(sClient, &info) != B_OK
			|| info.debugger_nub_thread >= 0)
			finish(sFailResult, "the client has crashed or quit");
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


//!	Sends this message and all that were started before it.
static void
send_messages(RemoteMessage& message)
{
	message.Flush();
	uint8 buffer[1024];
	sEndpoint->Send(buffer, sBuffer->Read(buffer, sizeof(buffer), true));
}


static void
receive(void* data, size_t size)
{
	while (size > 0) {
		const int32 received = sEndpoint->Receive(data, size);
		if (received <= 0)
			finish(sFailResult, "no answer from the client");
		data = (uint8*)data + received;
		size -= received;
	}
}


/*!	Puts the data of the next message \a code in sData and returns its size.
	Skips other messages, as the mouse may be over the window.
*/
static uint32
receive_message(uint16 code)
{
	uint16 receivedCode;
	uint32 size;
	do {
		receive(&receivedCode, sizeof(receivedCode));
		receive(&size, sizeof(size));
		size -= sizeof(receivedCode) + sizeof(size);
		if (size > sizeof(sData))
			finish(sFailResult, "wrong length of a message");
		receive(sData, size);
	} while (receivedCode != code);
	return size;
}


//!	Without a \a figure, this only checks the green background.
static bool
check_drawing(const figure* figure)
{
	const rgb_color red = { 255, 0, 0, 255 };
	const rgb_color green = { 0, 255, 0, 255 };
	const rgb_color blue = { 0, 0, 255, 255 };

	RemoteMessage message(NULL, sBuffer);
	message.Start(RP_FILL_RECT_COLOR);
	message.Add(kToken);
	message.Add(BRect(0, 0, 319, 239));
	message.Add(green);
	if (figure != NULL) {
		BGradientLinear gradient(BPoint(0, 0), BPoint(320, 0));
		gradient.AddColor(red, 0);
		gradient.AddColor(blue, 255);
		message.Start(figure->code);
		message.Add(kToken);
		message.AddList(figure->geometry, figure->count);
		message.AddGradient(gradient);
	}
	message.Start(RP_READ_BITMAP);
	message.Add(kToken);
	message.Add(BRect(160, 100, 160, 100));
	message.Add(false);
	send_messages(message);
	// The pixel follows the token and six other numbers.
	if (receive_message(RP_READ_BITMAP_RESULT) != 32)
		finish(sFailResult, "the bitmap has a wrong size");
	const uint8* bgr = sData + 28;
	const int mixed = figure != NULL ? 127 : 0;
	const bool right = abs(bgr[0] - mixed) <= 20 && abs(bgr[2] - mixed) <= 20
		&& abs(bgr[1] - (figure != NULL ? 0 : 255)) <= 20;
	printf("%s: %s: color (%d, %d, %d)\n", right ? "ok" : "WRONG",
		figure != NULL ? figure->name : "background", bgr[2], bgr[1], bgr[0]);
	return right;
}


int
main(int argc, char** argv)
{
	sBuffer = new StreamingRingBuffer(16 * 1024);

	BNetEndpoint listener;
	listener.SetReuseAddr();
	listener.SetTimeout(kTimeout);
	if (listener.Bind(BNetAddress("127.0.0.1", 10917)) != B_OK
		|| listener.Listen() != B_OK)
		finish(kCannotRun, "cannot listen on port 10917");

	const char* arguments[] = { "/boot/system/apps/RemoteDesktop", "127.0.0.1",
		"-p", "10917", "-w", "320", "-h", "240", NULL };
	if (argc > 1)
		arguments[0] = argv[1];
	sClient = load_image(8, arguments, (const char**)environ);
	if (sClient < 0)
		finish(kCannotRun, "cannot start the client");
	signal(SIGPIPE, SIG_IGN);
	resume_thread(sClient);
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	sEndpoint = listener.Accept(kTimeout / 1000);
	if (sEndpoint == NULL)
		finish(kCannotRun, "the client does not connect");
	receive_message(RP_INIT_CONNECTION);

	// The client gives up if it gets an answer before its view is in the window.
	BMessage get(B_GET_PROPERTY);
	get.AddSpecifier("Messenger");
	get.AddSpecifier("View", "RemoteView");
	get.AddSpecifier("Window", "RemoteDesktop");
	BMessage reply;
	BMessenger view;
	BMessenger(NULL, sClient).SendMessage(&get, &reply, kTimeout, kTimeout);
	if (reply.FindMessenger("result", &view) != B_OK)
		finish(kCannotRun, "cannot find the view of the client");

	RemoteMessage message(NULL, sBuffer);
	message.Start(RP_INIT_CONNECTION);
	send_messages(message);
	receive_message(RP_UPDATE_DISPLAY_MODE);
	message.Start(RP_CREATE_STATE);
	message.Add(kToken);
	message.Start(RP_SET_PEN_SIZE);
	message.Add(kToken);
	message.Add(10.0f);
	send_messages(message);
	if (!check_drawing(NULL))
		finish(kCannotRun, "the client does not draw at all");
	sFailResult = kFailed;
	bool right = true;
	for (size_t i = 0; i < sizeof(kFigures) / sizeof(kFigures[0]); i++)
		right &= check_drawing(&kFigures[i]);

	BMessage click(B_MOUSE_DOWN);
	click.AddPoint("be:view_where", BPoint(10, 10));
	click.AddInt32("buttons", B_PRIMARY_MOUSE_BUTTON);
	click.AddInt32("clicks", 2);
	view.SendMessage(&click);
	// The position and the buttons have 12 bytes.
	int32 clicks = 0;
	if (receive_message(RP_MOUSE_DOWN) == 16)
		memcpy(&clicks, sData + 12, sizeof(clicks));
	right &= clicks == 2;
	printf("%s: double click: %d clicks (0: none sent)\n",
		clicks == 2 ? "ok" : "WRONG", (int)clicks);
	finish(right ? kPassed : kFailed, "all checks are done");
}
