/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_state_test.cpp
	\brief Tests that a picture doesn't change how the view draws after it.

	A bad app_server keeps drawing with the colors, pen, font, mode, transform
	and clip mask of the picture after DrawPicture(). It also uses a wrong center
	for transforms after SetOrigin() in a picture, and crashes when the picture
	contains an empty clip shape.

	The clip mask is usually deleted with the picture's state. A bad app_server
	would not only read the deleted mask, but also write through pointers in it,
	which could hit anything. So this only draws after a new shape first: the
	mask cache keeps that mask alive, and it merely stays in effect. What would
	use a deleted mask only runs once that worked.

	Everything is drawn into a bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <PictureProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum picture_change {
	kColors,
	kPenSize,
	kFont,
	kDrawingMode,
	kTransform,
	kClipShape,
	kClipPicture
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const int32 kWidth = 96;
static const int32 kHeight = 48;
static const int32 kComparedRows = 40;
	// the rows below are for the pictures themselves
static const BRect kMarker(0, 42, kWidth - 1, kHeight - 1);
static const float kClipWidth = 48;

static const rgb_color kRed = { 250, 10, 20, 255 };
static const rgb_color kBlue = { 10, 30, 250, 255 };
static const rgb_color kGreen = { 20, 200, 60, 255 };
static const uint32 kRedPixel = 0xfa0a14;
static const uint32 kGroundPixel = 0xffffff;

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static BBitmap* sBitmap;
static BView* sView;
static uint32 sExpected[kComparedRows][kWidth];
static int sFailed;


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


static void
check_server()
{
	if (sServer < 0)
		return;

	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sFailResult, "%s: app_server is gone", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sFailResult, "%s: app_server is in the debugger", sStep);
}


static status_t
watchdog(void*)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (system_time() < deadline) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "%s: not done within %d s", sStep,
		(int)(kTimeout / 1000000));
	return B_OK;
}


static uint32
pixel_at(int32 x, int32 y)
{
	const uint8* pixel = (const uint8*)sBitmap->Bits()
		+ y * sBitmap->BytesPerRow() + x * 4;
	return pixel[2] << 16 | pixel[1] << 8 | pixel[0];
}


//!	Clears the bitmap, and sets a new state of the view.
static void
start_drawing()
{
	memset(sBitmap->Bits(), 255, sBitmap->BitsLength());
	sView->PushState();
	sView->SetHighColor(kRed);
	sView->SetLowColor(kBlue);
	sView->SetFontSize(12);
}


//!	What a program draws, without setting anything itself.
static void
draw_contents()
{
	sView->FillRect(BRect(2, 2, 93, 9), B_SOLID_HIGH);
	sView->FillRect(BRect(2, 12, 93, 17), B_SOLID_LOW);
	sView->StrokeLine(BPoint(4, 22), BPoint(90, 22), B_SOLID_HIGH);
	sView->DrawString("Renku", BPoint(40, 36));
}


static void
finish_drawing()
{
	sView->PopState();
	sView->Sync();
	check_server();
}


static void
keep_expected()
{
	for (int32 y = 0; y < kComparedRows; y++) {
		for (int32 x = 0; x < kWidth; x++)
			sExpected[y][x] = pixel_at(x, y);
	}
}


static void
draw_expected()
{
	start_drawing();
	draw_contents();
	finish_drawing();
	keep_expected();
}


//!	Compares the bitmap with what was drawn before keep_expected().
static bool
compare(const char* name)
{
	for (int32 y = 0; y < kComparedRows; y++) {
		for (int32 x = 0; x < kWidth; x++) {
			if (pixel_at(x, y) == sExpected[y][x])
				continue;
			printf("%s: WRONG, (%d, %d) is %06x instead of %06x\n", name,
				(int)x, (int)y, (unsigned)pixel_at(x, y),
				(unsigned)sExpected[y][x]);
			fflush(stdout);
			sFailed++;
			return false;
		}
	}
	printf("%s: ok\n", name);
	fflush(stdout);
	return true;
}


//!	Makes sure that the marker was drawn, and clipped or not.
static void
check_marker(bool clipped)
{
	if (pixel_at(4, 44) != kRedPixel
		|| pixel_at(80, 44) != (clipped ? kGroundPixel : kRedPixel)) {
		finish(kCannotRun, "%s: the picture or clipping doesn't work: %06x, "
			"%06x", sStep, (unsigned)pixel_at(4, 44),
			(unsigned)pixel_at(80, 44));
	}
}


static void
end_picture()
{
	if (sView->EndPicture() == NULL) {
		check_server();
		finish(kCannotRun, "%s: cannot record the picture", sStep);
	}
}


/*!	Clips to the left half, with a shape that isn't in the mask cache yet: it has
	an extra point on its right edge, which is somewhere else each time.
*/
static void
clip_to_new_shape()
{
	static int32 count = 0;
	const float y = 1 + (system_time() + 7 * count++) % 4600000 / 100000.0;

	BShape shape;
	shape.MoveTo(BPoint(0, 0));
	shape.LineTo(BPoint(kClipWidth, 0));
	shape.LineTo(BPoint(kClipWidth, y));
	shape.LineTo(BPoint(kClipWidth, kHeight));
	shape.LineTo(BPoint(0, kHeight));
	shape.Close();
	sView->ClipToShape(&shape);
}


/*!	Records the marker and a \a change of the state. The picture starts with the
	state of start_drawing(), so that only the change makes a difference.
*/
static void
record(picture_change change, BPicture& picture)
{
	start_drawing();

	BPicture clip;
	if (change == kClipPicture) {
		sView->BeginPicture(&clip);
		sView->FillRect(BRect(0, 0, kClipWidth - 1, kHeight - 1));
		end_picture();
	}

	sView->BeginPicture(&picture);
	if (change == kClipShape)
		clip_to_new_shape();
	else if (change == kClipPicture)
		sView->ClipToPicture(&clip);

	sView->FillRect(kMarker);

	if (change == kColors) {
		sView->SetHighColor(kGreen);
		sView->SetLowColor(kGreen);
	} else if (change == kPenSize)
		sView->SetPenSize(5);
	else if (change == kFont)
		sView->SetFontSize(20);
	else if (change == kDrawingMode)
		sView->SetDrawingMode(B_OP_INVERT);
	else if (change == kTransform)
		sView->TranslateBy(20, 0);

	end_picture();
	finish_drawing();
}


static bool
draw_after(const char* name, const BPicture& picture, bool clipped)
{
	sStep = name;
	start_drawing();
	// All in one go: nobody else gets much time to push a mask out of the cache.
	sView->Window()->BeginViewTransaction();
	sView->DrawPictureAsync(&picture, B_ORIGIN);
	draw_contents();
	sView->Window()->EndViewTransaction();
	finish_drawing();
	check_marker(clipped);
	return compare(name);
}


static bool
check_change(const char* name, picture_change change)
{
	sStep = name;
	BPicture picture;
	record(change, picture);

	const bool clipped = change == kClipShape || change == kClipPicture;
	if (!draw_after(name, picture, clipped))
		return false;

	// The mask of a shape comes from the cache now, and is deleted.
	return !clipped || draw_after("the same again", picture, true);
}


//!	The state is popped while recording, which also deletes a clip mask.
static void
check_recorded_pop()
{
	const char* name = "PopState() while recording";
	sStep = name;
	BPicture picture;
	start_drawing();
	sView->PushState();
	clip_to_new_shape();
	sView->FillRect(kMarker);
	sView->BeginPicture(&picture);
	sView->PopState();
	end_picture();
	draw_contents();
	finish_drawing();
	check_marker(true);
	compare(name);
}


/*!	Changes the origin of a transformed view: in a picture that is drawn, or
	while recording one.
*/
static void
check_origin()
{
	static const char* const kNames[] = { "SetOrigin()",
		"SetOrigin() in a picture", "SetOrigin() while recording" };

	for (int32 way = 0; way < 3; way++) {
		sStep = kNames[way];
		BPicture picture;
		start_drawing();
		if (way == 1)
			sView->BeginPicture(&picture);
		sView->ScaleBy(2, 2);
		if (way == 2)
			sView->BeginPicture(&picture);
		sView->SetOrigin(10, 10);
		if (way == 2)
			end_picture();
		sView->FillRect(BRect(0, 0, 9, 9));
		if (way == 1) {
			end_picture();
			sView->PopState();
			sView->PushState();
			sView->DrawPicture(&picture, B_ORIGIN);
		}
		finish_drawing();

		if (way > 0)
			compare(kNames[way]);
		else if (pixel_at(12, 12) != kRedPixel || pixel_at(27, 27) != kRedPixel
			|| pixel_at(8, 8) != kGroundPixel || pixel_at(32, 32) != kGroundPixel)
			finish(kCannotRun, "%s doesn't work", sStep);
		else
			keep_expected();
	}
}


/*!	Removes the points of the clip shape in a flattened picture. libbe doesn't
	send such a shape by itself. A bad app_server uses a NULL mask then.
*/
static void
check_empty_shape()
{
	const char* name = "empty clip shape";
	sStep = name;
	BPicture picture;
	record(kClipShape, picture);

	BMallocIO flat;
	if (picture.Flatten(&flat) != B_OK)
		finish(kCannotRun, "%s: cannot flatten the picture", sStep);

	// two words of header, the count of nested pictures, the size of the data
	size_t offset = 4 * sizeof(int32);
	const size_t opHeaderSize = sizeof(uint16) + sizeof(uint32);
	uint8* data = (uint8*)flat.Buffer();
	while (true) {
		uint16 op;
		uint32 size;
		if (offset + opHeaderSize + 1 + 2 * sizeof(int32) > flat.BufferLength())
			finish(kCannotRun, "%s: no shape in the picture", sStep);
		memcpy(&op, data + offset, sizeof(op));
		memcpy(&size, data + offset + sizeof(op), sizeof(size));
		offset += opHeaderSize;
		if (op == B_PIC_CLIP_TO_SHAPE)
			break;
		offset += size;
	}
	// The counts of ops and points follow the inverse flag. The ops and points
	// stay behind them, unused.
	memset(data + offset + 1, 0, 2 * sizeof(int32));

	BPicture emptied;
	flat.Seek(0, SEEK_SET);
	if (emptied.Unflatten(&flat) != B_OK)
		finish(kCannotRun, "%s: cannot unflatten the picture", sStep);

	// As with ClipToShape(), an empty shape is ignored.
	draw_after(name, emptied, false);
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-PictureStateTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	const BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	sBitmap = new BBitmap(bounds, B_RGB32, true);
	if (sBitmap->InitCheck() != B_OK || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(bounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);

	draw_expected();
	if (pixel_at(90, 5) != kRedPixel || pixel_at(94, 5) != kGroundPixel)
		finish(kCannotRun, "cannot draw into the bitmap");

	sFailResult = kFailed;
	check_change("colors", kColors);
	check_change("pen size", kPenSize);
	check_change("font", kFont);
	check_change("drawing mode", kDrawingMode);
	check_change("transform", kTransform);
	check_recorded_pop();
	if (check_change("clip shape", kClipShape))
		check_change("clip picture", kClipPicture);
	else
		printf("clip picture: skipped, it would draw with a deleted mask\n");

	check_origin();

	// The last one, since it may crash app_server.
	draw_expected();
	check_empty_shape();

	finish(sFailed == 0 ? kPassed : kFailed, "%d checks failed", sFailed);
	return kCannotRun;
}
