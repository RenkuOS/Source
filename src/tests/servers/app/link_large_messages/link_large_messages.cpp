/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	\file link_large_messages.cpp
	\brief Sends large messages to the running app_server and back.

	The link between an application and app_server passes a single item of
	kMaxBufferSize (64 KiB) or more in an area, and everything else within the
	message. Three things have to work with that:

	- E1: A reply made of many small items that add up to more than 64 KiB has
	  to arrive. If it is never sent, the caller waits for it forever.
	- E2: An area that belongs to a command app_server ignores, like drawing
	  into a hidden window, has to be deleted, or app_server grows until it is
	  restarted.
	- E3: A drawing command whose items are each below 64 KiB, but not all
	  together, has to be drawn.

	Every check runs in a process of its own, as a lost reply blocks the
	application's connection to app_server for good.

	Usage: link_large_messages [E1] [E2] [E3]

	Exit code: 0 all is well, 1 a check failed, 2 a check could not run.
*/


#include <new>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <Shape.h>
#include <View.h>
#include <Window.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <ShapePrivate.h>

#include "link_message.h"


enum {
	kPass = 0,
	kFail = 1,
	kCannotRun = 2
};

static const char* const kVerdicts[] = { "PASS", "FAIL", "CANNOT RUN" };

// Every step here takes milliseconds on a PC. The limit is that long only so
// that a slow and busy Raspberry Pi is not mistaken for a hang.
static const bigtime_t kTimeLimit = 12000000;

static const char* sCheckName;
static volatile bigtime_t sDeadline;
static volatile int sTimeoutResult = kCannotRun;


static int
report(int result, const char* details)
{
	printf("%s: %s: %s\n", sCheckName, kVerdicts[result], details);
	fflush(stdout);
	return result;
}


/*!	Ends the process when the main thread is stuck in libbe. */
static status_t
watchdog(void*)
{
	while (system_time() < sDeadline)
		snooze(100000);

	char details[128];
	snprintf(details, sizeof(details),
		"still waiting for app_server after %d s%s",
		(int)(kTimeLimit / 1000000),
		sTimeoutResult == kCannotRun ? ", before the actual check" : "");
	_exit(report(sTimeoutResult, details));
	return B_OK;
}


/*!	From here on, a hang is the bug, and not a failed setup. */
static void
start_measuring()
{
	sDeadline = system_time() + kTimeLimit;
	sTimeoutResult = kFail;
}


// #pragma mark - E1


typedef void (*font_call)(const BFont& font, const char* text, int32 count,
	float* values);


static void
get_bounding_boxes(const BFont& font, const char* text, int32 count,
	float* values)
{
	font.GetBoundingBoxesAsGlyphs(text, count, B_SCREEN_METRIC,
		(BRect*)values);
}


static void
get_escapements(const BFont& font, const char* text, int32 count,
	float* values)
{
	font.GetEscapements(text, count, NULL, (BPoint*)values);
}


static void
get_escapements_and_offsets(const BFont& font, const char* text, int32 count,
	float* values)
{
	font.GetEscapements(text, count, NULL, (BPoint*)values,
		(BPoint*)values + count);
}


/*!	Asks for the metrics of \a count characters, and compares them with those
	of the same characters in a short text.
	The reply consists of \a arrays arrays with \a valuesPerChar floats for each
	character.
*/
static int
check_font_reply(font_call call, int32 count, int32 arrays,
	int32 valuesPerChar)
{
	static const float kUnset = -12345;
	static const int32 kLetters = 26;

	const int32 valueCount = count * arrays * valuesPerChar;
	char* text = new(std::nothrow) char[count + 1];
	float* values = new(std::nothrow) float[valueCount];
	if (text == NULL || values == NULL)
		return report(kCannotRun, "out of memory");

	for (int32 i = 0; i < count; i++)
		text[i] = 'a' + i % kLetters;
	text[count] = '\0';
	for (int32 i = 0; i < valueCount; i++)
		values[i] = kUnset;

	float expected[kLetters * 2 * 4];
	const int32 expectedCount = kLetters * arrays * valuesPerChar;
	for (int32 i = 0; i < expectedCount; i++)
		expected[i] = kUnset;

	BFont font(be_plain_font);
	call(font, text, kLetters, expected);
	for (int32 i = 0; i < expectedCount; i++) {
		if (expected[i] == kUnset)
			return report(kCannotRun, "no metrics for a short text either");
	}

	start_measuring();
	bigtime_t start = system_time();
	call(font, text, count, values);
	bigtime_t duration = system_time() - start;

	int32 unset = 0;
	int32 wrong = 0;
	const int32 arraySize = count * valuesPerChar;
	const int32 expectedSize = kLetters * valuesPerChar;
	for (int32 i = 0; i < valueCount; i++) {
		int32 expectedIndex = i / arraySize * expectedSize
			+ i % arraySize % expectedSize;
		if (values[i] == kUnset)
			unset++;
		else if (values[i] != expected[expectedIndex])
			wrong++;
	}

	delete[] text;
	delete[] values;

	char details[160];
	snprintf(details, sizeof(details), "%d characters, reply of %d bytes: "
		"%d values, %d missing, %d wrong, after %d ms", (int)count,
		(int)(valueCount * sizeof(float)), (int)valueCount, (int)unset,
		(int)wrong, (int)(duration / 1000));
	return report(unset == 0 && wrong == 0 ? kPass : kFail, details);
}


static int
check_bounding_boxes()
{
	return check_font_reply(&get_bounding_boxes,
		kMaxBufferSize / sizeof(BRect) + 1000, 1, 4);
}


static int
check_escapements()
{
	return check_font_reply(&get_escapements,
		kMaxBufferSize / sizeof(BPoint) + 1000, 1, 2);
}


/*!	Unlike in the other two, neither of the two arrays is large enough for an
	area, so this needs a message of more than 64 KiB.
*/
static int
check_escapements_and_offsets()
{
	return check_font_reply(&get_escapements_and_offsets,
		kMaxBufferSize / (2 * sizeof(BPoint)) + 1000, 2, 2);
}


// #pragma mark - E2


/*!	Returns how many areas sent over a link \a team has, or -1 if its areas
	cannot be listed.
*/
static int32
count_link_areas(team_id team)
{
	int32 count = -1;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(team, &cookie, &info) == B_OK) {
		if (count < 0)
			count = 0;
		if (strcmp(info.name, "LinkSenderArea") == 0)
			count++;
	}
	return count;
}


static int
check_unread_areas()
{
	// An app_server with the bug keeps all of these areas, about 3 MB.
	static const int32 kPolygons = 20;
	static const int32 kShapes = 5;
	static const int32 kAreas = kPolygons + 2 * kShapes;
		// a shape has one for its operations, and one for its points
	static const int32 kPoints = kMaxBufferSize / sizeof(BPoint) + 1000;
	static const int32 kTriangles = kMaxBufferSize / (2 * sizeof(uint32)) + 500;

	// app_server makes the application the owner of the port for its messages,
	// so the port doesn't tell.
	const team_id server = BApplication::Private::ServerLink()->TargetTeam();
	if (server < 0)
		return report(kCannotRun, "cannot find app_server");

	BPoint* points = new(std::nothrow) BPoint[kPoints];
	if (points == NULL)
		return report(kCannotRun, "out of memory");
	for (int32 i = 0; i < kPoints; i++)
		points[i].Set(i % 90, i / 90);

	BShape shape;
	for (int32 i = 0; i < kTriangles; i++) {
		shape.MoveTo(BPoint(i % 90, i / 90));
		shape.LineTo(BPoint(i % 90 + 1, i / 90));
		shape.LineTo(BPoint(i % 90, i / 90 + 1));
		shape.Close();
	}

	// The window is never shown.
	BWindow* window = new BWindow(BRect(100, 100, 250, 250),
		"link_large_messages", B_TITLED_WINDOW, 0);
	BView* view = new BView(window->Bounds(), "view", B_FOLLOW_NONE,
		B_WILL_DRAW);
	if (!window->Lock())
		return report(kCannotRun, "cannot lock the window");
	window->AddChild(view);
	window->Sync();

	int32 before = count_link_areas(server);

	// Within a transaction, app_server gets the areas at once, but the
	// commands only at the end. So this shows that there are areas to delete.
	start_measuring();
	window->BeginViewTransaction();
	for (int32 i = 0; i < kPolygons; i++)
		view->FillPolygon(points, kPoints);
	for (int32 i = 0; i < kShapes; i++)
		view->FillShape(&shape);
	int32 during = count_link_areas(server);
	window->EndViewTransaction();

	// When this returns, app_server is done with all commands before it.
	window->Sync();
	int32 after = count_link_areas(server);

	// Areas of other applications may be on their way right now.
	bigtime_t start = system_time();
	while (after > before && system_time() - start < 3000000) {
		snooze(50000);
		after = count_link_areas(server);
	}

	window->Quit();
	delete[] points;

	char details[160];
	snprintf(details, sizeof(details), "%d polygons and %d shapes into a hidden "
		"window: app_server had %d link areas before, %d during, %d after",
		(int)kPolygons, (int)kShapes, (int)before, (int)during, (int)after);
	if (before < 0 || (after >= 0 && during < before + kAreas))
		return report(kCannotRun, details);
	return report(after >= 0 && after <= before ? kPass : kFail, details);
}


// #pragma mark - E3


static const int32 kColumns = 48;
static const int32 kRows = 50;
static const int32 kCellSize = 6;


/*!	Draws \a count small squares as one shape, and returns how many cells
	of the bitmap are as they should be: black for those, white for the rest.
*/
static int32
draw_squares(BBitmap* bitmap, BView* view, int32 count, size_t& opSize,
	size_t& pointSize)
{
	BShape shape;
	for (int32 i = 0; i < count; i++) {
		float x = i % kColumns * kCellSize;
		float y = i / kColumns * kCellSize;
		shape.MoveTo(BPoint(x, y));
		shape.LineTo(BPoint(x + 4, y));
		shape.LineTo(BPoint(x + 4, y + 4));
		shape.LineTo(BPoint(x, y + 4));
		shape.Close();
	}

	int32 opCount;
	int32 pointCount;
	uint32* ops;
	BPoint* points;
	BShape::Private(shape).GetData(&opCount, &pointCount, &ops, &points);
	opSize = opCount * sizeof(uint32);
	pointSize = pointCount * sizeof(BPoint);

	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());
	view->SetHighColor(0, 0, 0);
	view->FillShape(&shape);
	view->Sync();

	int32 correct = 0;
	for (int32 i = 0; i < kColumns * kRows; i++) {
		int32 x = i % kColumns * kCellSize + 2;
		int32 y = i / kColumns * kCellSize + 2;
		const uint8* pixel = (const uint8*)bitmap->Bits()
			+ y * bitmap->BytesPerRow() + x * 4;
		uint8 color = i < count ? 0 : 255;
		if (pixel[0] == color && pixel[1] == color && pixel[2] == color)
			correct++;
	}
	return correct;
}


static int
check_drawing()
{
	static const int32 kCells = kColumns * kRows;

	BRect frame(0, 0, kColumns * kCellSize - 1, kRows * kCellSize - 1);
	BBitmap* bitmap = new BBitmap(frame, B_RGB32, true);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock())
		return report(kCannotRun, "cannot create the bitmap");
	BView* view = new BView(frame, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap->AddChild(view);

	size_t opSize;
	size_t pointSize;
	if (draw_squares(bitmap, view, 1000, opSize, pointSize) != kCells)
		return report(kCannotRun, "a shape below 64 KiB is not drawn either");

	start_measuring();
	int32 correct = draw_squares(bitmap, view, 1800, opSize, pointSize);

	// An even larger one, with the points in an area, always worked. It also
	// shows that the one before didn't break the link.
	size_t largeOpSize;
	size_t largePointSize;
	int32 largeCorrect = draw_squares(bitmap, view, 2200, largeOpSize,
		largePointSize);

	bitmap->Unlock();
	delete bitmap;

	char details[200];
	snprintf(details, sizeof(details), "shape of %d + %d bytes: %d of %d cells "
		"correct; shape of %d + %d bytes: %d of %d cells correct", (int)opSize,
		(int)pointSize, (int)correct, (int)kCells, (int)largeOpSize,
		(int)largePointSize, (int)largeCorrect, (int)kCells);
	if (opSize >= kMaxBufferSize || pointSize >= kMaxBufferSize
		|| opSize + pointSize <= kMaxBufferSize
		|| largePointSize < kMaxBufferSize) {
		return report(kCannotRun, details);
	}
	return report(correct == kCells && largeCorrect == kCells ? kPass : kFail,
		details);
}


// #pragma mark -


static const struct {
	const char*	group;
	const char*	name;
	int			(*function)();
} kChecks[] = {
	{ "E1", "E1 bounding boxes", &check_bounding_boxes },
	{ "E1", "E1 escapements", &check_escapements },
	{ "E1", "E1 escapements and offsets", &check_escapements_and_offsets },
	{ "E2", "E2 unread areas", &check_unread_areas },
	{ "E3", "E3 drawing", &check_drawing }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);


/*!	Runs a check in this process. */
static int
run_check(int32 index)
{
	sCheckName = kChecks[index].name;
	sDeadline = system_time() + kTimeLimit;
	thread_id thread = spawn_thread(&watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		return report(kCannotRun, "cannot start the watchdog");

	status_t status;
	BApplication app("application/x-vnd.Renku-LinkLargeMessages", &status);
	if (status != B_OK)
		return report(kCannotRun, "no connection to app_server");

	return kChecks[index].function();
}


/*!	Runs a check in a new process, and returns its result. */
static int
start_check(const char* program, int32 index)
{
	char argument[16];
	snprintf(argument, sizeof(argument), "%d", (int)index);

	sCheckName = kChecks[index].name;
	pid_t child = fork();
	if (child == 0) {
		execlp(program, program, "--run", argument, (char*)NULL);
		_exit(report(kCannotRun, "cannot start the program again"));
	}
	if (child < 0)
		return report(kCannotRun, "cannot start a process");

	// The process ends itself in time, this is for when even that fails.
	bigtime_t end = system_time() + 2 * kTimeLimit + 5000000;
	while (system_time() < end) {
		int status;
		if (waitpid(child, &status, WNOHANG) == child) {
			if (WIFEXITED(status) && WEXITSTATUS(status) <= kCannotRun)
				return WEXITSTATUS(status);
			return report(kCannotRun, "the process crashed");
		}
		snooze(20000);
	}

	kill(child, SIGKILL);
	return report(kCannotRun, "the process did not end");
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--run") == 0) {
		int32 index = atoi(argv[2]);
		if (index < 0 || index >= kCheckCount)
			return kCannotRun;
		return run_check(index);
	}

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "E1") != 0 && strcmp(argv[i], "E2") != 0
			&& strcmp(argv[i], "E3") != 0) {
			printf("Usage: %s [E1] [E2] [E3]\n", argv[0]);
			return kCannotRun;
		}
	}

	bool failed = false;
	bool incomplete = false;
	for (int32 i = 0; i < kCheckCount; i++) {
		bool selected = argc == 1;
		for (int j = 1; j < argc; j++)
			selected |= strcmp(argv[j], kChecks[i].group) == 0;
		if (!selected)
			continue;

		int result = start_check(argv[0], i);
		failed |= result == kFail;
		incomplete |= result == kCannotRun;
	}

	int result = failed ? kFail : incomplete ? kCannotRun : kPass;
	printf("%s\n", kVerdicts[result]);
	return result;
}
