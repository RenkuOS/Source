/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_blend_layer_test.cpp
	\brief Tests that app_server doesn't trust layers in picture data.

	Picture data once had pointers to layers. The test uploads pictures with
	such a pointer between two rects: NULL, or an address that is never mapped.
	app_server must ignore it and draw both rects. A bad one reads from there and
	crashes, which ends the test. To see each check fail, pass its index in
	kChecks (2 to 7) to run no other.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>

#include <AppServerLink.h>
#include <PictureProtocol.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum draw_type { kDrawPicture, kClipToPicture, kRecordedLayer, kNestedLayers };

struct layer_check {
	const char*		name;
	draw_type		type;
	const addr_t*	layer;
	int				second;	// brightness of the second rect
};

static const addr_t kNullAddress = 0, kUnmappedAddress = 0x800;
	// both are below USER_BASE on all platforms

static const layer_check kChecks[] = {
	// The first two show that the pictures are right, and are played.
	{ "DrawPicture() without a layer", kDrawPicture, NULL, 0 },
	{ "ClipToPicture() without a layer", kClipToPicture, NULL, 0 },
	{ "layer in a recorded picture", kRecordedLayer, NULL, 0 },
	{ "layer in a layer", kNestedLayers, NULL, 127 },
	{ "DrawPicture() with NULL", kDrawPicture, &kNullAddress, 0 },
	{ "DrawPicture() with a bad one", kDrawPicture, &kUnmappedAddress, 0 },
	{ "ClipToPicture() with NULL", kClipToPicture, &kNullAddress, 0 },
	{ "ClipToPicture() with a bad one", kClipToPicture, &kUnmappedAddress, 0 }
};
static const int32 kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);
static const BRect kBounds(0, 0, 63, 31);
static const BRect kFirstRect(8, 8, 23, 23);
static const BRect kSecondRect(40, 8, 55, 23);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;	// until pictures work


//!	Exits at once: the main thread may wait for app_server in libbe forever.
static void
finish(int result, const char* reason)
{
	printf("%s: %s: %s\n", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN", sStep, reason);
	_exit(result);
}


static status_t
watchdog(void*)
{
	// It takes well below a second, but a Raspberry Pi may be under load.
	for (int32 i = 0; i < 300; i++) {
		snooze(100000);
		// A crashed app_server may be kept in the debugger.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0)
			finish(sFailResult, "app_server has crashed");
	}
	finish(sFailResult, "not done within 30 s");
	return B_OK;
}


static void
write_op(BDataIO& data, uint16 op, const void* arguments, uint32 size)
{
	data.Write(&op, sizeof(op));
	data.Write(&size, sizeof(size));
	data.Write(arguments, size);
}


static void
draw(BView* view, const layer_check& check)
{
	BMallocIO data;
	write_op(data, B_PIC_FILL_RECT, &kFirstRect, sizeof(BRect));
	if (check.layer != NULL)
		write_op(data, B_PIC_BLEND_LAYER, check.layer, sizeof(addr_t));
	write_op(data, B_PIC_FILL_RECT, &kSecondRect, sizeof(BRect));

	// the format of BPicture::Flatten(), without nested pictures
	const int32 header[4] = { 2, 0, 0, (int32)data.BufferLength() };
	BMallocIO stream;
	stream.Write(header, sizeof(header));
	stream.Write(data.Buffer(), data.BufferLength());
	stream.Seek(0, SEEK_SET);
	BPicture picture;
	if (picture.Unflatten(&stream) != B_OK)
		finish(sFailResult, "cannot upload a picture");

	if (check.type == kDrawPicture)
		view->DrawPicture(&picture, B_ORIGIN);
	else if (check.type == kClipToPicture) {
		view->ClipToPicture(&picture);
		view->FillRect(kBounds);
	} else if (check.type == kRecordedLayer) {
		view->BeginPicture(&picture);
		view->BeginLayer(255);
		view->FillRect(kFirstRect);
		view->EndLayer();
		view->FillRect(kSecondRect);
		view->DrawPicture(view->EndPicture(), B_ORIGIN);
	} else {
		// app_server records the inner layer into the outer one.
		view->BeginLayer(255);
		view->FillRect(kFirstRect);
		view->BeginLayer(128);
		view->FillRect(kSecondRect);
		view->EndLayer();
		view->EndLayer();
	}
	view->Sync();
}


static bool
run_check(const layer_check& check)
{
	sStep = check.name;
	BBitmap bitmap(kBounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(sFailResult, "cannot create a bitmap");
	memset(bitmap.Bits(), 0xff, bitmap.BitsLength());
	BView* view = new BView(kBounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	bitmap.AddChild(view);
	draw(view, check);
	// one pixel in each rect, and one between them
	const uint8* row = (const uint8*)bitmap.Bits() + 15 * bitmap.BytesPerRow();
	const int first = row[15 * 4], between = row[31 * 4], second = row[47 * 4];
	bitmap.Unlock();
	const bool passed = first < 5 && between > 250
		&& abs(second - check.second) < 5;
	printf("%s: %s (%d %d %d, expected 0 255 %d)\n", sStep,
		passed ? "ok" : "wrong", first, between, second, check.second);
	return passed;
}


int
main(int argc, char** argv)
{
	setbuf(stdout, NULL);
	status_t status;
	BApplication app("application/x-vnd.Renku-PictureBlendLayerTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect to app_server");
	sServer = BPrivate::AppServerLink().TargetTeam();
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (sServer < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot watch app_server");

	if (!run_check(kChecks[0]) || !run_check(kChecks[1]))
		finish(kCannotRun, "pictures don't work at all");

	sFailResult = kFailed;
	const int32 only = argc > 1 ? atoi(argv[1]) : 2;
	if (only < 2 || only >= kCheckCount)
		finish(kCannotRun, "there is no such check");
	bool passed = run_check(kChecks[only]);
	for (int32 i = 3; argc < 2 && i < kCheckCount; i++)
		passed &= run_check(kChecks[i]);
	sStep = "done";
	finish(passed ? kPassed : kFailed, passed ? "all ok" : "see above");
}
