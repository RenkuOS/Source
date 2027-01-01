/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_view_test.cpp
	\brief Tests what the view of RemoteDesktop draws, and how much of it again.

	The test is the server. Its client is a second process, as some of the
	messages made it crash: a window with a RemoteView, which reports what it is
	asked to draw in a shared area.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

#include <Application.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <Window.h>
#include <image.h>

#include "RemoteMessage.h"
#include "RemoteView.h"


enum { kPassed, kFailed, kCannotRun };

static const uint16 kPort = 10920;
static const char* const kAreaName = "remote_view_test";
static const bigtime_t kTimeout = 5000000;
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);
static const uint32 kToken = 1;
static const int32 kMaxUpdates = 64;

//!	What the client tells the test.
struct Shared {
	int32	count;
	BRect	updates[kMaxUpdates];
};

static const char* sPath;
static Shared* sShared;
static BNetEndpoint* sListener;
static BNetEndpoint* sEndpoint;
static team_id sClient = -1;
static bool sFailed;


// #pragma mark - client


class TestView : public RemoteView {
public:
	TestView(BRect frame)
		:
		RemoteView(frame, "127.0.0.1", kPort)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		RemoteView::Draw(updateRect);
		sShared->updates[atomic_get(&sShared->count) % kMaxUpdates] = updateRect;
		atomic_add(&sShared->count, 1);
	}
};


static int
run_client()
{
	// A crash just ends the client.
	disable_debugger(true);

	if (clone_area(kAreaName, (void**)&sShared, B_ANY_ADDRESS,
			B_READ_AREA | B_WRITE_AREA, find_area(kAreaName)) < 0)
		return kCannotRun;

	BApplication app("application/x-vnd.Renku-RemoteViewTest");
	BWindow* window = new BWindow(BRect(100, 100, 419, 339), "remote view",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL, B_AVOID_FOCUS);
	TestView* view = new TestView(window->Bounds());
	if (view->InitCheck() != B_OK)
		return kCannotRun;
	window->AddChild(view);
	window->Show();
	app.Run();
	return 0;
}


// #pragma mark - server


static void
finish(int result, const char* reason)
{
	if (sClient >= 0)
		kill_team(sClient);
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


static void
check(const char* name, bool right)
{
	printf("%s: %s\n", right ? "ok" : "WRONG", name);
	fflush(stdout);
	sFailed |= !right;
}


//!	A message to the client.
class Message {
public:
	Message(uint16 code, bool withToken = true)
	{
		Add(code);
		Add((uint32)0);
		if (withToken)
			Add(kToken);
	}

	template<typename T>
	Message& Add(const T& value)
	{
		fData.append((const char*)&value, sizeof(T));
		return *this;
	}

	void Send()
	{
		const uint32 size = fData.size();
		fData.replace(sizeof(uint16), sizeof(size), (const char*)&size, sizeof(size));
		for (size_t sent = 0; sent < size;) {
			const int32 result = sEndpoint->Send(fData.data() + sent, size - sent);
			if (result <= 0)
				return;
			sent += result;
		}
	}

private:
	std::string	fData;
};


//!	Fails if the client is gone or does not answer.
static bool
receive(void* data, size_t size)
{
	while (size > 0) {
		if (!sEndpoint->IsDataPending(kTimeout))
			return false;
		const int32 received = sEndpoint->Receive(data, size);
		if (received <= 0)
			return false;
		data = (uint8*)data + received;
		size -= received;
	}
	return true;
}


//!	Skips other messages, as the mouse may be over the window.
static bool
receive_message(uint16 code, std::string& data)
{
	uint16 receivedCode;
	uint32 size;
	do {
		if (!receive(&receivedCode, sizeof(receivedCode))
			|| !receive(&size, sizeof(size)) || size > 1024 * 1024)
			return false;
		data.assign(size - kHeaderSize, 0);
		if (!receive(&data[0], data.size()))
			return false;
	} while (receivedCode != code);
	return true;
}


//!	Returns how many pixels of \a rect are black, or -1 without an answer.
static int32
count_black(BRect rect)
{
	Message(RP_READ_BITMAP).Add(rect).Add(false).Send();
	// The bits follow the token and six other numbers.
	std::string data;
	if (!receive_message(RP_READ_BITMAP_RESULT, data)) {
		team_info info;
		printf("the client %s\n", get_team_info(sClient, &info) == B_OK
			? "does not answer" : "has crashed");
		return -1;
	}
	int32 black = 0;
	for (size_t i = 28; i + 4 <= data.size(); i += 4) {
		if ((uint8)data[i] < 64 && (uint8)data[i + 1] < 64 && (uint8)data[i + 2] < 64)
			black++;
	}
	return black;
}


//!	Waits until the client is idle, and returns what it has drawn since the last call.
static BRect
take_updates()
{
	count_black(BRect(0, 0, 0, 0));
		// The client has handled all messages after this.
	int32 count = atomic_get(&sShared->count);
	for (int32 idle = 0, i = 0; idle < 5 && i < 50; i++) {
		snooze(100000);
		const int32 newCount = atomic_get(&sShared->count);
		idle = count == newCount ? idle + 1 : 0;
		count = newCount;
	}

	BRect all;
	for (int32 i = 0; i < count && i < kMaxUpdates; i++)
		all = i == 0 ? sShared->updates[i] : all | sShared->updates[i];
	atomic_set(&sShared->count, 0);
	return all;
}


static void
check_updates(const char* name, BRect expected)
{
	const BRect rect = take_updates();
	printf("%s: (%g, %g, %g, %g), expected (%g, %g, %g, %g)\n", name, rect.left,
		rect.top, rect.right, rect.bottom, expected.left, expected.top,
		expected.right, expected.bottom);
	check(name, rect == expected);
}


//!	Starts a new client, and lets it draw a green background.
static void
start_client()
{
	if (sClient >= 0)
		kill_team(sClient);
	delete sEndpoint;
	atomic_set(&sShared->count, 0);

	const char* arguments[] = { sPath, "client", NULL };
	sClient = load_image(2, arguments, (const char**)environ);
	if (sClient < 0)
		finish(kCannotRun, "cannot start the client");
	resume_thread(sClient);
	sEndpoint = sListener->Accept(15000);
	std::string data;
	if (sEndpoint == NULL || !receive_message(RP_INIT_CONNECTION, data))
		finish(kCannotRun, "the client does not connect");

	// The client gives up if it gets an answer before its view is in the window.
	for (int32 i = 0; i < 100 && atomic_get(&sShared->count) == 0; i++)
		snooze(50000);
	if (atomic_get(&sShared->count) == 0)
		finish(kCannotRun, "the window of the client is not visible");

	const rgb_color green = { 0, 255, 0, 255 };
	Message(RP_INIT_CONNECTION, false).Send();
	Message(RP_CREATE_STATE).Send();
	Message(RP_SET_PEN_SIZE).Add(10.0f).Send();
	Message(RP_FILL_RECT_COLOR).Add(BRect(0, 0, 319, 239)).Add(green).Send();
	if (count_black(BRect(0, 0, 9, 9)) != 0)
		finish(kCannotRun, "the client does not draw");
	take_updates();
}


static void
check_pen_size()
{
	const rgb_color blue = { 0, 0, 255, 255 };
	Message(RP_STROKE_RECT_1PX_COLOR).Add(BRect(10, 10, 20, 20)).Add(blue).Send();
	Message(RP_STROKE_LINE).Add(BPoint(200, 100)).Add(BPoint(260, 100)).Send();
	const int32 width = count_black(BRect(230, 85, 230, 115));
	printf("a line with pen size 10 is %d pixels wide\n", (int)width);
	check("pen size after a rect with its own", width >= 9 && width <= 11);
	take_updates();
}


static void
check_line_array()
{
	const rgb_color black = { 0, 0, 0, 255 };
	Message(RP_STROKE_LINE_ARRAY).Add((int32)2)
		.Add(BPoint(200, 150)).Add(BPoint(260, 150)).Add(black)
		.Add(BPoint(210, 160)).Add(BPoint(250, 160)).Add(black).Send();
	check_updates("update of a line array", BRect(195, 145, 265, 165));
}


static void
check_cursor()
{
	Message(RP_SET_CURSOR_VISIBLE, false).Add(true).Send();
	Message(RP_MOVE_CURSOR_TO, false).Add(BPoint(100, 50)).Send();
	Message cursor(RP_SET_CURSOR, false);
	cursor.Add(BPoint(0, 0)).Add((int32)16).Add((int32)16).Add((int32)64)
		.Add((uint32)B_RGBA32).Add((uint32)0).Add((uint32)1024);
	for (int32 i = 0; i < 256; i++)
		cursor.Add((uint32)0xff0000ff);

	for (int32 i = 0; i < 5; i++)
		cursor.Send();
	take_updates();
	cursor.Send();
	check_updates("update of the sixth cursor", BRect(100, 50, 115, 65));
}


//!	For invalid UTF-8, app_server sends a location for each glyph that it draws.
static void
check_invalid_utf8()
{
	const char string[] = "A\x80\x80" "B";
	Message message(RP_DRAW_STRING_WITH_OFFSETS);
	message.Add((uint32)4);
	for (int32 i = 0; i < 4; i++)
		message.Add(string[i]);
	message.Add(BPoint(20, 200)).Add(BPoint(60, 200)).Add(BPoint(90, 200))
		.Add(BPoint(150, 200)).Send();

	std::string data;
	const bool replied = receive_message(RP_DRAW_STRING_RESULT, data);
	const int32 first = count_black(BRect(18, 185, 35, 202));
	const int32 last = count_black(BRect(148, 185, 165, 202));
	printf("black pixels of the first glyph: %d, of the last one: %d\n", (int)first,
		(int)last);
	check("glyphs of invalid UTF-8", replied && first > 0 && last > 0);
}


static void
check_long_string()
{
	start_client();
	const int32 kLength = 20000;
	Message message(RP_DRAW_STRING_WITH_OFFSETS);
	message.Add((uint32)kLength);
	for (int32 i = 0; i < kLength; i++)
		message.Add('W');
	for (int32 i = 0; i < kLength; i++)
		message.Add(BPoint(20 + i % 200, 100));
	message.Send();
	std::string data;
	const bool replied = receive_message(RP_DRAW_STRING_RESULT, data);

	// Don't wait for the client: it then asks app_server for the glyphs' boxes,
	// which may never answer if they have more than 64 KiB.
	snooze(500000);
	team_info info;
	check("string with 20000 locations",
		replied && get_team_info(sClient, &info) == B_OK);
}


static void
check_polygon(const char* name, int32 count, int32 sentCount)
{
	start_client();
	Message message(RP_FILL_POLYGON);
	message.Add(BRect(50, 50, 149, 149)).Add(true).Add(count);
	const BPoint corners[] = { BPoint(50, 50), BPoint(149, 50), BPoint(149, 149),
		BPoint(50, 149) };
	for (int32 i = 0; i < sentCount; i++)
		message.Add(corners[i * 4 / sentCount]);
	message.Send();
	// A polygon that is incomplete must not be drawn.
	check(name, count_black(BRect(95, 95, 104, 104))
		== (count == sentCount ? 100 : 0));
}


static void
check_empty_line_array()
{
	start_client();
	Message(RP_STROKE_LINE_ARRAY).Add((int32)0).Send();
	check("line array without lines", count_black(BRect(0, 0, 9, 9)) == 0);
}


static void
check_transform()
{
	start_client();
	const BRect clipping(100, 100, 199, 199);
	Message(RP_CONSTRAIN_CLIPPING_REGION).Add((int32)1).Add(clipping).Send();
	// not the identity, sx, shy, shx, sy, tx, ty
	Message(RP_SET_TRANSFORM).Add(false).Add(1.0).Add(0.0).Add(0.0).Add(1.0)
		.Add(120.0).Add(120.0).Send();
	check_updates("update of a transformation alone", BRect());

	Message(RP_FILL_RECT).Add(BRect(0, 0, 19, 19)).Send();
	check_updates("update of a transformed rect", clipping);
	check("transformed rect", count_black(BRect(120, 120, 139, 139)) == 400);

	Message(RP_SET_TRANSFORM).Add(true).Send();
	Message(RP_FILL_RECT).Add(BRect(110, 110, 114, 114)).Send();
	check_updates("update without the transformation", BRect(110, 110, 114, 114));
}


int
main(int argc, char** argv)
{
	if (argc > 1)
		return run_client();

	sPath = argv[0];
	signal(SIGPIPE, SIG_IGN);
	if (create_area(kAreaName, (void**)&sShared, B_ANY_ADDRESS, B_PAGE_SIZE,
			B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA) < 0)
		finish(kCannotRun, "cannot create the shared area");

	sListener = new BNetEndpoint;
	sListener->SetReuseAddr();
	if (sListener->Bind(BNetAddress("127.0.0.1", kPort)) != B_OK
		|| sListener->Listen() != B_OK)
		finish(kCannotRun, "cannot listen on the port");

	start_client();
	check_pen_size();
	check_line_array();
	check_cursor();
	check_invalid_utf8();

	check_long_string();
	check_polygon("polygon with 40000 points", 40000, 40000);
	check_polygon("polygon without its points", 100000000, 3);
	check_empty_line_array();
	check_transform();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
