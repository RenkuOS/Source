/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file rotated_locations_test.cpp
	\brief Tests that BView::DrawString() with locations puts rotated and
	sheared glyphs at these locations.

	The same letter is drawn at some locations with a single DrawString() that
	gets all of them, and with one DrawString() for each. Both must give the same
	pixels and the same pen location. Text that is neither rotated nor sheared is
	the control, and passes on a bad app_server, too.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum mode {
	kDirect,
	kTransformed,
	kMasked,
	kPicture,
	kClipped
		// to a part of the last letter: nothing is drawn if app_server expects
		// the text elsewhere
};

struct check {
	const char*	name;
	float		rotation;
	float		shear;
	float		size;
		// up to 30, text that is not rotated or sheared uses bitmap glyphs
	mode		drawingMode;
	uint16		face;
	bool		onlyLast;
		// draw only at the last location
	int32		allowed;
		// number of pixels that may differ
};

static const uint16 kLines = B_UNDERSCORE_FACE | B_STRIKEOUT_FACE;

// The ends of the lines are rounded to whole pixels along the baseline, before
// the rotation, so they can differ by a pixel.
static const check kChecks[] = {
	{ "plain, bitmap glyphs", 0, 90, 24, kDirect, 0, false, 0 },
	{ "plain, outlines", 0, 90, 40, kDirect, 0, false, 0 },
	{ "plain, view transform", 0, 90, 24, kTransformed, 0, false, 0 },
	{ "rotated by 90", 90, 90, 24, kDirect, 0, false, 0 },
	{ "rotated by 30", 30, 90, 40, kDirect, 0, false, 0 },
	{ "sheared", 0, 110, 24, kDirect, 0, false, 0 },
	{ "rotated and sheared", 30, 110, 40, kDirect, 0, false, 0 },
	{ "rotated, view transform", 30, 90, 24, kTransformed, 0, false, 0 },
	{ "rotated, clip mask", 90, 90, 40, kMasked, 0, false, 0 },
	{ "rotated, picture", 30, 90, 24, kPicture, 0, false, 0 },
	{ "rotated, small clipping", 90, 90, 40, kClipped, 0, true, 0 },
	{ "rotated, lines", 30, 90, 40, kDirect, kLines, true, 40 }
};

static const char* const kLetter = "R";
static const char* const kLetters = "RRRR";
static const int32 kLocationCount = 4;
static const BPoint kLocations[kLocationCount] = {
	BPoint(40, 60), BPoint(300, 50), BPoint(200, 250), BPoint(560, 400)
};

static const BRect kBounds(0, 0, 639, 479);
static const BRect kMask(0, 0, 550, 240);
static const BRect kClipping(540, 385, 555, 397);

// The locations go through different calculations, which may round differently.
static const int32 kTolerance = 8;

// All of it takes about a second; the rest is for a Raspberry Pi under load.
static const bigtime_t kTimeout = 40 * 1000000LL;

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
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


/*!	A white bitmap with the text of a check. */
class Canvas {
public:
	Canvas(const check& which, bool withLocations)
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 255, fBitmap.BitsLength());
		fBitmap.AddChild(fView);

		BPicture picture;
		if (which.drawingMode == kTransformed) {
			BAffineTransform transform;
			transform.RotateBy(BPoint(320, 240), 0.2);
			transform.ScaleBy(BPoint(320, 240), 0.9);
			fView->SetTransform(transform);
		} else if (which.drawingMode == kMasked) {
			BPicture mask;
			fView->BeginPicture(&mask);
			fView->FillRect(kMask);
			fView->EndPicture();
			fView->ClipToPicture(&mask);
		} else if (which.drawingMode == kClipped) {
			BRegion clipping(kClipping);
			fView->ConstrainClippingRegion(&clipping);
		} else if (which.drawingMode == kPicture)
			fView->BeginPicture(&picture);

		_DrawText(which, withLocations);

		if (which.drawingMode == kPicture) {
			if (fView->EndPicture() == NULL)
				finish(kCannotRun, "%s: cannot record a picture", sStep);
			fView->DrawPicture(&picture, B_ORIGIN);
		}

		fPenLocation = fView->PenLocation();
		fView->Sync();
		check_server();
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BPoint PenLocation() const
	{
		return fPenLocation;
	}

	/*!	Returns the number of pixels that differ from those of \a other, or
		from white.
	*/
	int32 CountDifferent(const Canvas* other) const
	{
		int32 count = 0;
		for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
			for (int32 x = 0; x <= (int32)kBounds.right; x++) {
				const uint8* pixel = _Pixel(x, y);
				const uint8* expected = other != NULL
					? other->_Pixel(x, y) : NULL;
				int32 difference = 0;
				for (int32 i = 0; i < 3; i++) {
					const int32 d = pixel[i]
						- (expected != NULL ? expected[i] : 255);
					difference = max_c(difference, d < 0 ? -d : d);
				}
				if (difference > kTolerance)
					count++;
			}
		}
		return count;
	}

private:
	void _DrawText(const check& which, bool withLocations)
	{
		BFont font(be_plain_font);
		font.SetSize(which.size);
		font.SetRotation(which.rotation);
		font.SetShear(which.shear);
		if (which.face != 0)
			font.SetFace(font.Face() | which.face);
		fView->SetFont(&font);

		const int32 first = which.onlyLast ? kLocationCount - 1 : 0;
		if (withLocations) {
			fView->DrawString(kLetters + first, kLocations + first,
				kLocationCount - first);
		} else {
			for (int32 i = first; i < kLocationCount; i++)
				fView->DrawString(kLetter, kLocations[i]);
		}
	}

	const uint8* _Pixel(int32 x, int32 y) const
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
	BPoint	fPenLocation;
};


/*!	Makes sure that what is special about a check has an effect at all. */
static void
verify_reference(const check& which, const Canvas& reference)
{
	if (reference.CountDifferent(NULL) < 40)
		finish(kCannotRun, "%s: single letters are not drawn", sStep);

	check simple = which;
	if (which.face != 0)
		simple.face = 0;
	else if (which.drawingMode == kTransformed || which.drawingMode == kMasked)
		simple.drawingMode = kDirect;
	else if (which.rotation != 0 || which.shear != 90) {
		simple.rotation = 0;
		simple.shear = 90;
	} else
		return;

	const Canvas simpleCanvas(simple, false);
	if (reference.CountDifferent(&simpleCanvas) < 40)
		finish(kCannotRun, "%s: this has no effect", sStep);
}


static bool
run_check(const check& which)
{
	sStep = which.name;
	const Canvas reference(which, false);
	verify_reference(which, reference);

	const Canvas canvas(which, true);
	const int32 different = canvas.CountDifferent(&reference);
	const BPoint pen = canvas.PenLocation();
	const BPoint expected = reference.PenLocation();
	const bool ok = different <= which.allowed
		&& fabs(pen.x - expected.x) < 0.1 && fabs(pen.y - expected.y) < 0.1;
	if (ok)
		printf("%s: ok\n", sStep);
	else {
		printf("%s: %d pixels differ (allowed: %d) of %d drawn, pen at %.2f, "
			"%.2f (expected %.2f, %.2f): WRONG\n", sStep, (int)different,
			(int)which.allowed, (int)reference.CountDifferent(NULL), pen.x,
			pen.y, expected.x, expected.y);
	}
	fflush(stdout);
	return ok;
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
	BApplication app("application/x-vnd.Renku-RotatedLocationsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	sFailResult = kFailed;
	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int failed = 0;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)count);
	return kCannotRun;
}
