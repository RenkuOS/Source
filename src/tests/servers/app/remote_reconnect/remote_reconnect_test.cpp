/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_reconnect_test.cpp
	\brief Tests that a client can always connect to a remote desktop.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its
	clients. Its window is filled on a click: a client that sees this after a
	click has input and display. One that doesn't read or send stands in for one
	whose machine has vanished: app_server can't tell the difference.

	Without the fix, no client is accepted while the silent one is connected, and
	what a broken or stray connection has sent swallows messages of the next one.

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

static const char* const kPort = "10912";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static bool sFailed;
static volatile int32 sRectsToDraw;
static sem_id sDrawn;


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
	for (int32 i = 0; i < 580; i++) {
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


static bool
wait_for(sem_id semaphore, bigtime_t timeout)
{
	return acquire_sem_etc(semaphore, 1, B_RELATIVE_TIMEOUT, timeout) == B_OK;
}


static void
check(const char* name, bool passed)
{
	printf("%s: %s\n", passed ? "ok" : "WRONG", name);
	sFailed |= !passed;
}


//!	A client, with a thread that connects and reads what app_server sends.
struct Client {
	BNetEndpoint	endpoint;
	volatile bool	silent, closing;
	sem_id			welcome, filled;
	thread_id		thread;

	Client()
	{
		silent = closing = false;
		welcome = create_sem(0, "welcome");
		filled = create_sem(0, "filled");
		thread = spawn_thread(_Run, "client", B_NORMAL_PRIORITY, this);
		resume_thread(thread);
	}

	~Client()
	{
		closing = true;
		silent = false;
		status_t result;
		wait_for_thread(thread, &result);
	}

	void Send(uint16 code, const void* data, uint32 size, uint32 claimedSize)
	{
		uint8 message[64];
		claimedSize += kHeaderSize;
		memcpy(message, &code, sizeof(code));
		memcpy(message + sizeof(code), &claimedSize, sizeof(claimedSize));
		memcpy(message + kHeaderSize, data, size);
		endpoint.Send(message, kHeaderSize + size);
	}

	void Click()
	{
		const struct { BPoint where; int32 buttons, clicks; } down
			= { BPoint(150, 150), 1, 1 }, up = { BPoint(150, 150), 0, 0 };
		Send(RP_MOUSE_DOWN, &down, 16, 16);
		Send(RP_MOUSE_UP, &up, 12, 12);
	}

	//!	Returns whether app_server answers, and the window is filled on a click.
	bool Works()
	{
		if (!wait_for(welcome, 8000000))
			return false;
		release_sem(welcome);

		// The window may not be visible at first.
		while (wait_for(filled, 0))
			;
		for (int32 i = 0; i < 16; i++) {
			Click();
			if (wait_for(filled, 500000))
				return true;
		}
		return false;
	}

	bool Receive(void* data, uint32 size)
	{
		while (size > 0) {
			while (silent)
				snooze(10000);
			if (closing)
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

	static status_t _Run(void* data)
	{
		Client& self = *(Client*)data;
		while (self.endpoint.Connect("127.0.0.1", atoi(kPort)) != B_OK)
			snooze(50000);
		self.Send(RP_INIT_CONNECTION, "", 0, 0);

		uint16 code;
		uint32 size;
		while (self.Receive(&code, 2) && self.Receive(&size, 4)) {
			if (code > RP_STROKE_LINE_GRADIENT || size < kHeaderSize)
				finish(sFailResult, "a client got a broken message");
			uint8 buffer[4096];
			for (size -= kHeaderSize; size > 0;) {
				const uint32 part = min_c(size, (uint32)sizeof(buffer));
				if (!self.Receive(buffer, part))
					return B_ERROR;
				size -= part;
			}
			if (code == RP_INIT_CONNECTION)
				release_sem(self.welcome);
			else if (code == RP_FILL_RECT)
				release_sem(self.filled);
		}
		return B_OK;
	}
};


struct TestView : BView {
	TestView(BRect frame)
		:
		BView(frame, "canvas", B_FOLLOW_NONE, B_WILL_DRAW)
	{
	}

	virtual void MouseDown(BPoint where)
	{
		if (sRectsToDraw == 0) {
			FillRect(Bounds());
			Flush();
			return;
		}

		for (; sRectsToDraw > 0; sRectsToDraw--)
			StrokeRect(Bounds());
		Sync();
		release_sem(sDrawn);
	}
};


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);
	sDrawn = create_sem(0, "drawn");
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	// The client has to run before the desktop is created, as app_server waits
	// for it when it has too much to send.
	Client* client = new Client;

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteReconnectTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();

	BWindow* window = new BWindow(BRect(100, 100, 199, 199), "remote reconnect",
		B_BORDERED_WINDOW, B_WILL_ACCEPT_FIRST_CLICK);
	window->AddChild(new TestView(window->Bounds()));
	window->Show();
	if (!client->Works())
		finish(kCannotRun, "the first client doesn't work");
	sFailResult = kFailed;

	// These 800 KB are far more than the buffers on the way to the client take.
	sStep = "silent client";
	client->silent = true;
	sRectsToDraw = 30000;
	client->Click();
	if (wait_for(sDrawn, 3000000))
		finish(kCannotRun, "app_server doesn't wait for the client");
	Client* next = new Client;
	const bool replaced = next->Works();
	check("a client replaces a silent one", replaced);
	delete client;
	client = next;
	if (!replaced && !client->Works())
		finish(kFailed, "no other client can connect");
	check("blocked drawing goes on", wait_for(sDrawn, 10000000));

	// Without the fix, the next client's first message is taken for the rest.
	sStep = "broken client";
	client->Send(RP_MOUSE_MOVED, "", 0, kHeaderSize);
	delete client;
	client = new Client;
	check("a client follows a broken one", client->Works());

	sStep = "stray connections";
	BNetEndpoint* garbage = new BNetEndpoint;
	BNetEndpoint* nothing = new BNetEndpoint;
	if (garbage->Connect("127.0.0.1", atoi(kPort)) != B_OK
		|| garbage->Send("GET / HTTP/1.1\r\n\r\n", 18) != 18
		|| nothing->Connect("127.0.0.1", atoi(kPort)) != B_OK)
		finish(kCannotRun, "cannot connect");
	check("stray connections don't replace a client", client->Works());
	delete garbage;
	delete nothing;
	delete client;
	client = new Client;
	check("a client follows stray connections", client->Works());

	window->Lock();
	window->Quit();
	sStep = "result";
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
