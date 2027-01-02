/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_reconnect_test.cpp
	\brief Tests that pictures survive a restart of app_server.

	app_server is not restarted. Instead, the test makes libbe believe that its
	app_server is gone. It then drops the connection, which makes app_server
	delete all that belongs to this program, and connects again. As far as this
	program can tell, that is a new app_server.

	This tests libbe, not app_server. Everything is drawn into bitmaps, nothing
	appears on screen, and other programs are not affected.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <new>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <DataIO.h>
#include <Message.h>
#include <Picture.h>
#include <View.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>
#include <RosterPrivate.h>


static const BRect kBounds(0, 0, 31, 15);
static const rgb_color kBackground = { 255, 255, 255, 255 };
static const rgb_color kRed = { 200, 0, 0, 255 };
static const rgb_color kGreen = { 0, 200, 0, 255 };
static const rgb_color kBlue = { 0, 0, 200, 255 };

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
report(const char* name, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


//!	A locked bitmap with a view to draw into.
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			cannot_run("cannot create a bitmap");
		fBitmap.AddChild(fView);
		fView->SetHighColor(kBackground);
		fView->FillRect(kBounds);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BView* View()
	{
		return fView;
	}

	bool HasColor(int32 x, rgb_color color)
	{
		fView->Sync();
		const uint8* pixel = (const uint8*)fBitmap.Bits()
			+ 8 * fBitmap.BytesPerRow() + x * 4;
		return pixel[0] == color.blue && pixel[1] == color.green
			&& pixel[2] == color.red;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


//!	Fills the left half, and draws \a inner, if any.
static void
record(BPicture* picture, rgb_color color, BPicture* inner = NULL)
{
	Canvas canvas;
	BView* view = canvas.View();
	view->BeginPicture(picture);
	view->SetHighColor(color);
	view->FillRect(BRect(0, 0, 15, 15));
	if (inner != NULL)
		view->DrawPicture(inner, BPoint(16, 0));
	if (view->EndPicture() != picture)
		cannot_run("cannot record a picture");
}


static bool
draws(const BPicture& picture, rgb_color left, rgb_color right = kBackground)
{
	Canvas canvas;
	canvas.View()->DrawPicture(&picture, B_ORIGIN);
	return canvas.HasColor(8, left) && canvas.HasColor(24, right);
}


static void
unflatten(BPicture* picture, BPicture& from)
{
	BMallocIO stream;
	if (from.Flatten(&stream) != B_OK)
		cannot_run("cannot flatten a picture");
	stream.Seek(0, SEEK_SET);
	if (picture->Unflatten(&stream) != B_OK)
		cannot_run("cannot unflatten a picture");
}


static void
reconnect()
{
	BPrivate::PortLink* link = BApplication::Private::ServerLink();
	link->SetTargetTeam(-1);
	BMessage message(kMsgAppServerStarted);
	be_app->MessageReceived(&message);
	if (link->TargetTeam() < 0)
		cannot_run("cannot connect to app_server again");
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-PictureReconnectTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	BPicture recorded;
	record(&recorded, kRed);
	BPicture nested;
	record(&nested, kGreen, &recorded);

	BPicture unflattened;
	unflatten(&unflattened, recorded);
	BPicture unflattenedNested;
	unflatten(&unflattenedNested, nested);

	BMessage archive;
	if (nested.Archive(&archive) != B_OK)
		cannot_run("cannot archive a picture");
	BPicture unarchived(&archive);

	BPicture replaced;
	record(&replaced, kBlue);
	unflatten(&replaced, recorded);

	// Not archived or flattened before the restart
	BPicture onlyRecorded;
	record(&onlyRecorded, kBlue, &recorded);

	if (!draws(recorded, kRed) || !draws(nested, kGreen, kRed)
		|| !draws(unflattened, kRed) || !draws(unflattenedNested, kGreen, kRed)
		|| !draws(unarchived, kGreen, kRed)
		|| !draws(onlyRecorded, kBlue, kRed)) {
		cannot_run("pictures are not drawn even before the restart");
	}
	report("Unflatten() replaces a recorded picture", draws(replaced, kRed));

	// libbe must not touch a deleted picture. Put a copy of another one in its
	// place, so that doing so is harmless here, and changes the copy.
	void* memory = malloc(sizeof(BPicture));
	void* copy = malloc(sizeof(BPicture));
	if (memory == NULL || copy == NULL)
		cannot_run("no memory");
	BPicture* deleted = new(memory) BPicture;
	record(deleted, kBlue);
	deleted->~BPicture();
	memcpy(memory, (const void*)&recorded, sizeof(BPicture));
	memcpy(copy, memory, sizeof(BPicture));

	reconnect();

	report("a deleted picture is not touched",
		memcmp(memory, copy, sizeof(BPicture)) == 0);
	report("recorded picture", draws(recorded, kRed));
	report("recorded picture with a nested one",
		draws(onlyRecorded, kBlue, kRed));
	report("the same after archiving it", draws(nested, kGreen, kRed));
	report("unflattened picture", draws(unflattened, kRed));
	report("unflattened picture with a nested one",
		draws(unflattenedNested, kGreen, kRed));
	report("unarchived picture with a nested one",
		draws(unarchived, kGreen, kRed));

	reconnect();
	report("unflattened picture after another restart",
		draws(unflattened, kRed));

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
