/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_lifetime_test.cpp
	\brief Tests how the running app_server frees and copies pictures.

	Usage: picture_lifetime_test [leak | clip]; without an argument, both run.

	- \c leak uploads and deletes an archived BPicture many times, then copies
	  and deletes a BPicture that contains another one. The memory of app_server
	  must not grow by the size of these pictures.
	- \c clip draws copies of a picture that contains ClipToPicture(). They must
	  be clipped like the original. Then it draws pictures nested deeper than
	  app_server allows. An app_server that loses the pictures nested in a copy
	  crashes, so this check comes last.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <DataIO.h>
#include <Message.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// One step is a single upload or drawing of a small picture. That takes
// milliseconds, also on a Raspberry Pi; the rest is for a machine under load.
static const bigtime_t kStepTimeout = 20 * 1000000LL;
static const bigtime_t kLeakTimeout = 40 * 1000000LL;

// The picture contains a bitmap of 57600 bytes. This is below the 64 KiB from
// which on ServerLink transfers an area, so only the picture itself can leak.
static const BRect kLeakBounds(0, 0, 119, 119);
static const int32 kWarmUpCount = 100;
static const int32 kLeakCount = 1000;

static const BRect kClipBounds(0, 0, 63, 63);
static const BRect kMaskRect(0, 0, 31, 63);

// More than kMaxNestingDepth in ServerPicture.cpp
static const int32 kDeepCount = 100;

static team_id sServer = -1;
static const char* volatile sStep;
static volatile int sStepResult = kCannotRun;
static int64 sDeadline = B_INFINITE_TIMEOUT;
static int32 sFinished;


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


/*!	Starts a step that app_server has to complete within kStepTimeout.
	\param result The exit code if it does not, or if it crashes.
*/
static void
begin_step(const char* step, int result)
{
	atomic_set64(&sDeadline, B_INFINITE_TIMEOUT);
	sStep = step;
	sStepResult = result;
	atomic_set64(&sDeadline, system_time() + kStepTimeout);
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
	while (true) {
		snooze(100000);
		check_server();
		if (system_time() > atomic_get64(&sDeadline)) {
			finish(sStepResult, "no answer from app_server within %d s: %s",
				(int)(kStepTimeout / 1000000), sStep);
		}
	}
	return B_OK;
}


static team_id
server_team()
{
	// app_server makes the application the owner of the port for its messages,
	// so the port doesn't tell.
	BPrivate::AppServerLink link;
	return link.TargetTeam();
}


static int64
server_memory()
{
	int64 total = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(sServer, &cookie, &info) == B_OK)
		total += info.ram_size;
	if (total == 0)
		finish(kCannotRun, "cannot read the memory use of app_server");
	return total;
}


/*!	A bitmap with a view to draw into, locked while it exists. */
class Canvas {
public:
	Canvas(BRect bounds)
		:
		fBitmap(bounds, B_RGB32, true),
		fView(new BView(bounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		fBitmap.AddChild(fView);
		fView->SetHighColor(255, 255, 255);
		fView->FillRect(bounds);
		fView->SetHighColor(0, 0, 0);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BView* View()
	{
		return fView;
	}

	const uint8* PixelAt(int32 x, int32 y) const
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


static void
end_picture(BView* view)
{
	if (view->EndPicture() == NULL) {
		check_server();
		finish(kCannotRun, "cannot record a picture");
	}
}


// #pragma mark - leak


static void
upload_pictures(BMessage& archive, ssize_t size, int32 count, bigtime_t timeout)
{
	for (int32 i = 0; i < count; i++) {
		begin_step("upload an archived picture", kFailed);
		BPicture picture(&archive);
		// The local data is gone after the upload, so this downloads it again.
		BMallocIO data;
		if (picture.Flatten(&data) != B_OK
			|| data.BufferLength() < (size_t)size) {
			check_server();
			finish(kCannotRun, "cannot upload a picture");
		}
		if (system_time() > timeout)
			finish(kCannotRun, "too slow, only %d uploads", (int)i);
	}
}


static void
copy_pictures(const BPicture& outer, int32 count, bigtime_t timeout)
{
	for (int32 i = 0; i < count; i++) {
		begin_step("copy a picture that contains another one", kFailed);
		BPicture copy(outer);
		// A failed copy is empty.
		BMallocIO data;
		if (copy.Flatten(&data) != B_OK) {
			check_server();
			finish(kCannotRun, "cannot copy a picture");
		}
		if (system_time() > timeout)
			finish(kCannotRun, "too slow, only %d copies", (int)i);
	}
}


/*!	Returns whether app_server kept less than half of the kLeakCount pictures:
	it grows by all of them or, apart from noise, not at all.
*/
static bool
check_growth(const char* what, ssize_t size, int64 before)
{
	const int64 growth = server_memory() - before;
	const int64 limit = (int64)size * kLeakCount / 2;
	const bool passed = growth < limit;
	printf("leak: %d pictures of %d bytes %s and deleted, app_server used "
		"%lld KiB, grew by %lld KiB, limit %lld KiB: %s\n", (int)kLeakCount,
		(int)size, what, (long long)before / 1024, (long long)growth / 1024,
		(long long)limit / 1024, passed ? "ok" : "LEAK");
	fflush(stdout);
	return passed;
}


static bool
check_leak()
{
	begin_step("record a picture with a bitmap", kCannotRun);
	BMessage archive;
	BPicture outer;
	{
		Canvas source(kLeakBounds);
		BBitmap bitmap(kLeakBounds, B_RGB32);
		if (bitmap.InitCheck() != B_OK)
			finish(kCannotRun, "cannot create a bitmap");
		memset(bitmap.Bits(), 0x55, bitmap.BitsLength());

		BPicture picture;
		source.View()->BeginPicture(&picture);
		source.View()->DrawBitmap(&bitmap, B_ORIGIN);
		end_picture(source.View());
		if (picture.Archive(&archive) != B_OK)
			finish(kCannotRun, "cannot archive a picture");

		source.View()->BeginPicture(&outer);
		source.View()->DrawPicture(&picture, B_ORIGIN);
		end_picture(source.View());
	}

	const void* data;
	ssize_t size;
	if (archive.FindData("_data", B_RAW_TYPE, &data, &size) != B_OK
		|| size < (ssize_t)(kLeakBounds.Width() * kLeakBounds.Height() * 4)) {
		finish(kCannotRun, "the archived picture has no bitmap");
	}

	// The first pictures fill the caches of the allocator.
	bigtime_t timeout = system_time() + kLeakTimeout;
	upload_pictures(archive, size, kWarmUpCount, timeout);
	int64 before = server_memory();
	upload_pictures(archive, size, kLeakCount, timeout);
	const bool passed = check_growth("uploaded", size, before);

	timeout = system_time() + kLeakTimeout;
	copy_pictures(outer, kWarmUpCount, timeout);
	before = server_memory();
	copy_pictures(outer, kLeakCount, timeout);
	return check_growth("copied in another one", size, before) && passed;
}


// #pragma mark - clip


/*!	Draws the picture, and returns whether it filled only the mask in red. */
static bool
draws_clipped(const BPicture* picture)
{
	Canvas canvas(kClipBounds);
	canvas.View()->DrawPicture(picture, B_ORIGIN);
	canvas.View()->Sync();
	check_server();

	const uint8* inside = canvas.PixelAt(16, 32);
	const uint8* outside = canvas.PixelAt(48, 32);
	const bool clipped = inside[2] > 200 && inside[1] < 50 && inside[0] < 50
		&& outside[2] > 200 && outside[1] > 200 && outside[0] > 200;
	printf("clip: %s: inside (%d, %d, %d), outside (%d, %d, %d): %s\n", sStep,
		inside[2], inside[1], inside[0], outside[2], outside[1], outside[0],
		clipped ? "ok" : "WRONG");
	fflush(stdout);
	return clipped;
}


/*!	Has each picture clip to the previous one, and draws them all. From some
	depth on, app_server may leave out the clipping, but it must not crash.
*/
static void
draw_deep_pictures()
{
	BPicture* previous = NULL;
	for (int32 i = 0; i < kDeepCount; i++) {
		begin_step("draw deeply nested pictures", kFailed);
		Canvas canvas(kClipBounds);
		BView* view = canvas.View();
		BPicture* picture = new BPicture;
		view->BeginPicture(picture);
		if (previous != NULL)
			view->ClipToPicture(previous);
		view->FillRect(kMaskRect);
		end_picture(view);

		view->DrawPicture(picture, B_ORIGIN);
		view->Sync();
		check_server();

		delete previous;
		previous = picture;
	}
	delete previous;
	printf("clip: drew %d pictures nested in each other: ok\n",
		(int)kDeepCount);
	fflush(stdout);
}


static bool
check_clip()
{
	begin_step("record the pictures", kCannotRun);
	BPicture mask;
	BPicture clipped;
	BPicture outer;
	{
		Canvas source(kClipBounds);
		BView* view = source.View();

		view->BeginPicture(&mask);
		view->FillRect(kMaskRect);
		end_picture(view);

		view->BeginPicture(&clipped);
		view->ClipToPicture(&mask);
		view->SetHighColor(255, 0, 0);
		view->FillRect(kClipBounds);
		end_picture(view);

		// app_server records a copy of the clipped picture.
		view->BeginPicture(&outer);
		view->DrawPicture(&clipped, B_ORIGIN);
		end_picture(view);
	}

	begin_step("draw the original", kCannotRun);
	if (!draws_clipped(&clipped))
		finish(kCannotRun, "the original picture is not drawn as expected");

	bool passed = true;
	{
		begin_step("draw a copy", kFailed);
		BPicture copy(clipped);
		passed = draws_clipped(&copy) && passed;
	}

	begin_step("draw a picture that draws the original", kFailed);
	passed = draws_clipped(&outer) && passed;

	{
		begin_step("draw a copy of that picture", kFailed);
		BPicture copy(outer);
		passed = draws_clipped(&copy) && passed;
	}

	// Archiving downloads the nested pictures by their tokens.
	begin_step("draw that picture from an archive", kFailed);
	BMessage archive;
	status_t status = outer.Archive(&archive);
	if (status != B_OK) {
		printf("clip: cannot archive that picture: %s\n", strerror(status));
		return false;
	}
	BPicture unarchived(&archive);
	passed = draws_clipped(&unarchived) && passed;

	draw_deep_pictures();
	return passed;
}


int
main(int argc, char** argv)
{
	const bool leak = argc == 1 || strcmp(argv[1], "leak") == 0;
	const bool clip = argc == 1 || strcmp(argv[1], "clip") == 0;
	if (argc > 2 || (!leak && !clip))
		finish(kCannotRun, "usage: %s [leak | clip]", argv[0]);

	begin_step("connect", kCannotRun);
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-PictureLifetimeTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	sServer = server_team();
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	bool passed = true;
	if (leak)
		passed = check_leak();
	if (clip)
		passed = check_clip() && passed;

	finish(passed ? kPassed : kFailed, "%s", passed
		? "app_server frees and copies pictures correctly"
		: "see the checks above");
	return kCannotRun;
}
