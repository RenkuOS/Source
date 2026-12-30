/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_shrunk_clipping_test.cpp
	\brief Tests that a remote desktop's client gets all clipping changes.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its
	client. app_server changes the clipping while it plays a picture that clips,
	and while it draws a workspaces view, to keep the background off the
	miniature windows. Without the fix, the client isn't told.

	The desktop listens on kPort until app_server is restarted.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ViewPrivate.h>

#define CLIENT_COMPILE
#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const char* const kPort = "10916";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);

// On the screen, which has 640 x 480 pixels as long as no client changes it.
static const BRect kFrame(100, 100, 399, 299);
static const BRect kPictureFrame(100, 100, 199, 299);
static const BRect kPictureClip(110, 110, 129, 129);

static team_id sServer = -1;
static bool sFailed;

// The clipping of each drawing engine, by token. There are only two or three,
// with tokens close together.
static BRegion sClipping[64];

// The kinds of drawing that the client has checked.
enum { kInPicture = 1, kAfterPicture = 2, kBackground = 4, kAll = 7 };
static int32 sChecked;
static const sem_id sWelcome = create_sem(0, "welcome");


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
	finish(kCannotRun, "timeout, the client hasn't seen everything drawn");
	return B_OK;
}


//!	Checks the \a clipping of the first drawing of each \a kind.
static void
check(int32 kind, const char* name, const BRegion& clipping,
	const BRegion& expected)
{
	if ((atomic_get(&sChecked) & kind) != 0)
		return;
	const bool passed = clipping == expected;
	const BRect frame = clipping.Frame();
	printf("%s: %s (%d rects in %g, %g, %g, %g)\n", passed ? "ok" : "WRONG",
		name, (int)clipping.CountRects(), frame.left, frame.top, frame.right,
		frame.bottom);
	sFailed |= !passed;
	atomic_or(&sChecked, kind);
}


static bool
receive(BNetEndpoint& endpoint, void* data, uint32 size)
{
	while (size > 0) {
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
	BRegion& clipping = sClipping[token % 64];
	static BRect sLastStroke;
	BRect rect;
	memcpy((void*)&rect, data, sizeof(rect));

	switch (code) {
		case RP_INIT_CONNECTION:
			release_sem(sWelcome);
			break;
		case RP_CONSTRAIN_CLIPPING_REGION:
		{
			int32 count;
			memcpy(&count, data, sizeof(count));
			clipping.MakeEmpty();
			for (data += sizeof(count); count-- > 0; data += sizeof(rect)) {
				memcpy((void*)&rect, data, sizeof(rect));
				clipping.Include(rect);
			}
			break;
		}
		// Only our picture and the drawing after it use ellipses.
		case RP_FILL_ELLIPSE:
			check(kInPicture, "a picture is clipped", clipping, kPictureClip);
			break;
		case RP_STROKE_ELLIPSE:
			check(kAfterPicture, "the clipping ends with the picture", clipping,
				kPictureFrame);
			break;
		// The workspaces view strokes and fills each miniature window, and then
		// fills the whole workspace.
		case RP_STROKE_RECT_1PX_COLOR:
			sLastStroke = rect;
			break;
		case RP_FILL_RECT_COLOR:
			if (sLastStroke.IsValid() && rect.Contains(sLastStroke)) {
				BRegion expected = clipping;
				expected.Exclude(sLastStroke);
				check(kBackground, "a workspace's background leaves out its "
					"window", clipping, expected);
			}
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
			finish(kCannotRun, "the client got a broken message");
		// handle_message() may read more than a short message has.
		uint8* data = (uint8*)calloc(size + 32, 1);
		if (receive(endpoint, data, size))
			handle_message(code, data);
		free(data);
	}
	return B_OK;
}


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	// The client has to run before the desktop is created, as app_server waits
	// for it when it has too much to send.
	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));

	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteClippingTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();
	acquire_sem(sWelcome);

	// Without a title: app_server waits for the client when it draws text.
	BWindow* window = new BWindow(kFrame, "", B_NO_BORDER_WINDOW_LOOK,
		B_NORMAL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* view = new BView(kPictureFrame.OffsetToCopy(B_ORIGIN), "picture",
		B_FOLLOW_NONE, B_WILL_DRAW);
	window->AddChild(view);
	// The window itself is the miniature window in this one.
	BView* workspaces = new BView(BRect(100, 0, 299, 199), "workspaces",
		B_FOLLOW_NONE, kWorkspacesViewFlag);
	window->AddChild(workspaces);
	window->Show();

	window->Lock();
	const BRect ellipse(0, 0, 79, 79);
	view->BeginPicture(new BPicture);
	view->ClipToRect(kPictureClip.OffsetByCopy(-kFrame.left, -kFrame.top));
	view->FillEllipse(ellipse);
	BPicture* picture = view->EndPicture();
	window->Unlock();

	// Nothing can be drawn until the window is visible.
	while (atomic_get(&sChecked) != kAll) {
		window->Lock();
		view->DrawPicture(picture, B_ORIGIN);
		view->StrokeEllipse(ellipse);
		workspaces->Invalidate();
		view->Sync();
		window->Unlock();
		snooze(250000);
	}

	window->Lock();
	window->Quit();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
