/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file malformed_requests_test.cpp
	\brief Tests that the running app_server refuses malformed requests.

	Sends requests with missing data or impossible sizes, which libbe never
	does, so this uses the link to app_server directly. Each check first sends a
	good request of the same kind. Name one or more checks as arguments to run
	only those. In the order they are run, with what a bad app_server does:

	- deltas: bounding boxes of strings, without the escapement deltas. It
	  answers with boxes that come from uninitialized memory.
	- cursor: two cursors with the same data. They are the same one, so that
	  deleting the first also deletes the second.
	- subpictures: a picture that claims to have 2^31 - 1 others in it. It looks
	  for all of them, which is expected to keep a CPU busy for a minute or
	  so, even after this test has ended.
	- picture, text, count: a negative size of a picture, text of 2^31 - 1
	  bytes, and a negative number of strings. It crashes when built with a
	  GCC that throws an exception for an impossible array size. Otherwise the
	  allocation just fails, and these checks pass.
	- strings: bounding boxes of four strings, of which only one is sent. It
	  reads and frees uninitialized pointers.

	Run "strings" on a bad app_server only in a virtual machine, and restart
	app_server afterwards: its heap may be damaged. The others write nothing
	out of bounds.

	Text is drawn into a bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <BitmapPrivate.h>
#include <PortLink.h>
#include <ServerProtocol.h>
#include <ServerProtocolStructs.h>
#include <TokenSpace.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// app_server answers within milliseconds. The rest is for a Raspberry Pi under
// load. Looking for 2^31 - 1 pictures takes longer than that on any machine.
static const bigtime_t kReplyTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 40 * 1000000LL;

static const int32 kStringCount = 4;

static team_id sServer = -1;
static const char* volatile sStep = "connect";
static volatile int sStepResult = kCannotRun;
static int32 sFinished;
static int32 sFailedChecks;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	printf("%s: ", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	_exit(result);
}


/*!	\param result The exit code if app_server crashes or hangs in this step. */
static void
begin_step(const char* step, int result)
{
	sStep = step;
	sStepResult = result;
}


static void
check_server()
{
	if (sServer < 0)
		return;

	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sStepResult, "app_server is gone after: %s", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sStepResult, "app_server is in the debugger after: %s", sStep);
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		check_server();
	}
	finish(sStepResult, "not done within %d s: %s",
		(int)(kTimeout / 1000000), sStep);
	return B_OK;
}


//!	Sends what is in \a link, and returns the code of the reply.
static status_t
get_reply(BPrivate::ServerLink& link)
{
	int32 code = B_ERROR;
	status_t status = link.Flush(kReplyTimeout);
	if (status == B_OK)
		status = link.GetNextMessage(code, kReplyTimeout);
	check_server();
	if (status != B_OK) {
		finish(sStepResult, "no answer from app_server: %s (%s)", sStep,
			strerror(status));
	}
	return code;
}


static void
expect_accepted(status_t status)
{
	if (status != B_OK)
		finish(kCannotRun, "%s: refused (%s)", sStep, strerror(status));
}


static void
report(bool passed, const char* result)
{
	printf("%s: %s: %s\n", sStep, result, passed ? "ok" : "WRONG");
	fflush(stdout);
	if (!passed)
		sFailedChecks++;
}


static void
expect_refused(status_t status)
{
	report(status != B_OK, status != B_OK ? strerror(status) : "accepted");
}


// #pragma mark - bounding boxes


/*!	Asks for the bounding boxes of \a count strings, but only sends some of the
	strings and deltas.
*/
static status_t
request_boxes(int32 count, int32 sentStrings, int32 sentDeltas)
{
	const uint32 font = be_plain_font->FamilyAndStyle();
	BPrivate::AppServerLink link;
	link.StartMessage(AS_GET_BOUNDINGBOXES_STRINGS);
	link.Attach<uint16>(font >> 16);
	link.Attach<uint16>(font & 0xffff);
	link.Attach<float>(12);
	link.Attach<float>(0);
		// rotation
	link.Attach<float>(90);
		// shear
	link.Attach<float>(0);
		// false bold width
	link.Attach<uint8>(B_BITMAP_SPACING);
	link.Attach<uint32>(0);
		// flags
	link.Attach<font_metric_mode>(B_SCREEN_METRIC);
	link.Attach<int32>(count);
	for (int32 i = 0; i < sentStrings; i++)
		link.AttachString("malformed");
	const escapement_delta delta = { 0, 0 };
	for (int32 i = 0; i < sentDeltas; i++)
		link.Attach<escapement_delta>(delta);
	return get_reply(link);
}


static void
request_good_boxes()
{
	begin_step("boxes of strings", kCannotRun);
	expect_accepted(request_boxes(kStringCount, kStringCount, kStringCount));
}


static void
check_deltas()
{
	request_good_boxes();
	begin_step("boxes without deltas", kFailed);
	expect_refused(request_boxes(kStringCount, kStringCount, 0));
}


static void
check_count()
{
	request_good_boxes();
	begin_step("boxes of -1 strings", kFailed);
	expect_refused(request_boxes(-1, 0, 0));
}


static void
check_strings()
{
	// The good request also leaves pointers to its strings, which are freed, on
	// the stack of app_server: most likely those are what it frees again.
	request_good_boxes();
	begin_step("boxes with missing strings", kFailed);
	expect_refused(request_boxes(kStringCount, 1, 0));
}


// #pragma mark - cursors


static status_t
request_cursor(uint32 code, const void* data, size_t size, int32& token)
{
	BPrivate::AppServerLink link;
	link.StartMessage(code);
	link.Attach(data, size);
	status_t status = get_reply(link);
	if (status == B_OK)
		status = link.Read<int32>(&token);
	return status;
}


static void
delete_cursor(int32 token)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_DELETE_CURSOR);
	link.Attach<int32>(token);
	link.Flush(kReplyTimeout);
}


static void
check_cursor()
{
	begin_step("two cursors with the same data", kCannotRun);
	const uint8 data[68] = { 16, 1, 0, 0 };
	int32 first;
	int32 second;
	int32 clone;
	expect_accepted(request_cursor(AS_CREATE_CURSOR, data, sizeof(data),
		first));
	expect_accepted(request_cursor(AS_CREATE_CURSOR, data, sizeof(data),
		second));
	expect_accepted(request_cursor(AS_CLONE_CURSOR, &second, sizeof(second),
		clone));
	delete_cursor(clone);

	begin_step("second cursor after deleting the first", kFailed);
	delete_cursor(first);
	const status_t status = request_cursor(AS_CLONE_CURSOR, &second,
		sizeof(second), clone);
	report(status == B_OK, status == B_OK ? "still there" : "gone");
	if (status == B_OK)
		delete_cursor(clone);
	delete_cursor(second);
}


// #pragma mark - pictures


//!	The picture is never drawn, so its data may be anything.
static status_t
request_picture(int32 subPictures, int32 size, bool sendSize)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_CREATE_PICTURE);
	link.Attach<int32>(subPictures);
	if (sendSize) {
		link.Attach<int32>(size);
		link.Attach<int32>(0);
			// the data
	}
	const status_t status = get_reply(link);
	int32 token;
	if (status == B_OK && link.Read<int32>(&token) == B_OK) {
		link.StartMessage(AS_DELETE_PICTURE);
		link.Attach<int32>(token);
		link.Flush(kReplyTimeout);
	}
	return status;
}


static void
check_subpictures()
{
	begin_step("picture", kCannotRun);
	expect_accepted(request_picture(0, sizeof(int32), true));
	begin_step("picture with missing subpictures", kFailed);
	expect_refused(request_picture(INT32_MAX, 0, false));
}


static void
check_picture()
{
	begin_step("picture", kCannotRun);
	expect_accepted(request_picture(0, sizeof(int32), true));
	begin_step("picture of -1 bytes", kFailed);
	expect_refused(request_picture(0, -1, true));
}


// #pragma mark - text


static void
attach_text(BPrivate::ServerLink& link, int32 code, int32 length)
{
	const BPoint location(8, 40);
	link.StartMessage(code);
	if (code == AS_DRAW_STRING) {
		ViewDrawStringInfo info;
		memset((void*)&info, 0, sizeof(info));
		info.stringLength = length;
		info.location = location;
		link.Attach<ViewDrawStringInfo>(info);
		link.Attach("W", 1);
	} else {
		link.Attach<int32>(length);
		link.Attach<int32>(1);
			// number of locations
		link.Attach("W", 1);
		link.Attach<BPoint>(location);
	}
}


/*!	Draws text into the bitmap, waits for it, and returns whether that changed
	any pixel.
*/
static bool
draw_text(BPrivate::ServerLink& link, BBitmap& bitmap, int32 code, int32 length)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	attach_text(link, code, length);
	link.StartMessage(AS_SYNC);
	expect_accepted(get_reply(link));

	// The last byte of a pixel is not used.
	const uint8* bits = (const uint8*)bitmap.Bits();
	for (int32 i = 0; i < (int32)bitmap.BitsLength(); i++) {
		if (i % 4 != 3 && bits[i] != 255)
			return true;
	}
	return false;
}


static void
check_text_code(BPrivate::ServerLink& link, BBitmap& bitmap, int32 code,
	const char* goodStep, const char* badStep)
{
	begin_step(goodStep, kCannotRun);
	if (!draw_text(link, bitmap, code, 1))
		finish(kCannotRun, "%s: nothing is drawn", sStep);

	begin_step(badStep, kFailed);
	const bool drawn = draw_text(link, bitmap, code, INT32_MAX);
	report(!drawn, drawn ? "drawn" : "not drawn");
}


/*!	This needs the link to a window. That of a BWindow is private, so this makes
	one for a bitmap like BBitmap does, with only its top view.
*/
static void
check_text()
{
	begin_step("create a window for a bitmap", kCannotRun);
	const BRect bounds(0, 0, 63, 63);
	BBitmap bitmap(bounds, B_RGB32);
	const port_id replyPort = create_port(10, "malformed requests reply");
	const port_id looperPort = create_port(10, "malformed requests looper");
	if (bitmap.InitCheck() != B_OK || replyPort < 0 || looperPort < 0)
		finish(kCannotRun, "cannot create a bitmap or port");

	port_id serverPort;
	{
		BPrivate::AppServerLink link;
		serverPort = link.SenderPort();
	}
	port_id windowPort;
	{
		BPrivate::PortLink link(serverPort, replyPort);
		link.StartMessage(AS_CREATE_OFFSCREEN_WINDOW);
		link.Attach<int32>(BBitmap::Private(&bitmap).ServerToken());
		link.Attach<BRect>(bounds);
		link.Attach<uint32>((uint32)B_NO_BORDER_WINDOW_LOOK);
		link.Attach<uint32>((uint32)B_NORMAL_WINDOW_FEEL);
		link.Attach<uint32>(0);
			// flags
		link.Attach<uint32>(B_CURRENT_WORKSPACE);
		link.Attach<int32>(-1);
			// no handler
		link.Attach<port_id>(replyPort);
		link.Attach<port_id>(looperPort);
		link.AttachString("malformed requests");
		expect_accepted(get_reply(link));
		if (link.Read<port_id>(&windowPort) != B_OK)
			finish(kCannotRun, "app_server sent no port for the window");
	}

	BPrivate::PortLink link(windowPort, replyPort);
	const rgb_color white = { 255, 255, 255, 255 };
	link.StartMessage(AS_VIEW_CREATE_ROOT);
	link.Attach<int32>(1000);
		// token, there is no other view
	link.AttachString("top view");
	link.Attach<BRect>(bounds);
	link.Attach<BPoint>(B_ORIGIN);
	link.Attach<uint32>(B_FOLLOW_ALL);
	link.Attach<uint32>(0);
		// event mask
	link.Attach<uint32>(0);
		// event options
	link.Attach<uint32>(B_WILL_DRAW);
	link.Attach<bool>(false);
		// hidden
	link.Attach<rgb_color>(white);
	link.Attach<int32>(B_NULL_TOKEN);
		// parent

	check_text_code(link, bitmap, AS_DRAW_STRING, "text",
		"text of 2^31 - 1 bytes");
	check_text_code(link, bitmap, AS_DRAW_STRING_WITH_OFFSETS,
		"text with locations", "text with locations of 2^31 - 1 bytes");

	// Recording it is implemented separately. app_server deletes the picture
	// when the test ends.
	begin_step("recorded text of 2^31 - 1 bytes", kFailed);
	link.StartMessage(AS_VIEW_BEGIN_PICTURE);
	attach_text(link, AS_DRAW_STRING_WITH_OFFSETS, INT32_MAX);
	link.StartMessage(AS_VIEW_END_PICTURE);
	expect_accepted(get_reply(link));
	report(true, "app_server still answers");

	begin_step("delete the window", kCannotRun);
	link.StartMessage(AS_DELETE_WINDOW);
	expect_accepted(get_reply(link));
	delete_port(looperPort);
	delete_port(replyPort);
}


// #pragma mark -


static const struct {
	const char*	name;
	void		(*function)();
} kChecks[] = {
	// The harmless ones first, see above.
	{ "deltas", check_deltas },
	{ "cursor", check_cursor },
	{ "subpictures", check_subpictures },
	{ "picture", check_picture },
	{ "text", check_text },
	{ "count", check_count },
	{ "strings", check_strings }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);


static bool
is_selected(const char* name, int argc, char** argv)
{
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], name) == 0)
			return true;
	}
	return argc == 1;
}


int
main(int argc, char** argv)
{
	for (int i = 1; i < argc; i++) {
		int32 check = 0;
		while (check < kCheckCount && strcmp(argv[i], kChecks[check].name) != 0)
			check++;
		if (check == kCheckCount)
			finish(kCannotRun, "there is no check \"%s\"", argv[i]);
	}

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-MalformedRequestsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	for (int32 i = 0; i < kCheckCount; i++) {
		if (is_selected(kChecks[i].name, argc, argv))
			kChecks[i].function();
	}

	// app_server may only have stopped after its last answer.
	sStepResult = kFailed;
	snooze(500000);
	check_server();

	if (sFailedChecks > 0)
		finish(kFailed, "%d checks failed", (int)sFailedChecks);
	finish(kPassed, "app_server refuses malformed requests");
	return kCannotRun;
}
