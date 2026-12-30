/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file clip_scrolled_test.cpp
	\brief Tests that the running app_server clips scrolled views correctly.

	app_server draws the mask of a clip only for the visible part of the view
	if the clip is larger than that. A bad app_server takes the part at (0, 0)
	instead, so that nothing is left of the clip in a scrolled view, or it keeps
	using the mask from before the view was scrolled.

	Each check scrolls a view to several places and back, fills it, and compares
	the pixels with what the geometry of the clip says. It does so twice: with
	the clip set again after scrolling (then the mask may come from the cache of
	app_server), and with the clip set only once.

	Everything is drawn into a bitmap, nothing appears on screen. A bad
	app_server draws wrong pixels, but only within that bitmap.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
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

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum check {
	kShape,
	kInverseShape,
	kRotatedRect,
	kPicture,
	kInversePicture,
	kScaledPicture,
	kNested,
	kNestedInverse,
	kLayer,
	kClipInLayer,
	kOutsideLayer,
	kClipInNestedLayer,
	kCheckCount
};

static const char* const kNames[kCheckCount] = {
	"ClipToShape",
	"ClipToInverseShape",
	"ClipToRect, rotated",
	"ClipToPicture",
	"ClipToInversePicture",
	"ClipToPicture with origin and scale",
	"small shape in a large one",
	"inverse of a small shape and of a large one",
	"layer in a clipped view",
	"clip in a layer",
	"fill after a layer outside of the view",
	"clip set in a nested layer, used after it"
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const BRect kBitmapBounds(0, 0, 95, 79);
static const BRect kViewFrame(10, 6, 73, 53);

// The large clip: squares of kTile pixels, kPeriod pixels apart. It is larger
// than the view, and reaches into it at all of the places below.
static const int32 kTile = 24;
static const int32 kPeriod = 40;
static const int32 kStart = -80;
static const int32 kColumns = 10;
static const int32 kRows = 15;

// The small clip fits into the view, and only shows at (150, 0).
static const BRect kSmall(155, 3, 205, 43);
static const BRect kRotated(-20, -30, 180, 320);

static const BPoint kPictureOffset(13, 7);
static const BPoint kPictureOrigin(5, 3);
static const float kPictureScale = 2;

// Starts without scrolling, that is the control.
static const BPoint kPlaces[] = {
	BPoint(0, 0), BPoint(0, 300), BPoint(0, 0), BPoint(150, 0), BPoint(0, 300),
	BPoint(-30, -50), BPoint(170, 470), BPoint(150, 0), BPoint(0, 0)
};
static const int32 kPlaceCount = sizeof(kPlaces) / sizeof(kPlaces[0]);

static const rgb_color kBlack = { 0, 0, 0, 255 };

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


static void
add_rect(BShape& shape, BRect rect)
{
	shape.MoveTo(rect.LeftTop());
	shape.LineTo(rect.RightTop());
	shape.LineTo(rect.RightBottom());
	shape.LineTo(rect.LeftBottom());
	shape.Close();
}


static BRect
tile_rect(int32 column, int32 row)
{
	const float left = kStart + column * kPeriod;
	const float top = kStart + row * kPeriod;
	return BRect(left, top, left + kTile, top + kTile);
}


// #pragma mark - expected pixels


/*!	Returns 1 if \a point is in \a rect, 0 if not, and -1 if it is so close to
	an edge that this depends on rounding and anti-aliasing.
*/
static int
in_rect(BPoint point, BRect rect, float margin = 1.6)
{
	if (rect.InsetByCopy(margin, margin).Contains(point))
		return 1;
	return rect.InsetByCopy(-margin, -margin).Contains(point) ? -1 : 0;
}


static int
in_tiles(BPoint point, float margin = 1.6)
{
	// the only tile that is close enough
	const float gap = kPeriod - kTile;
	const int32 column
		= (int32)floorf((point.x - kStart + gap / 2) / kPeriod);
	const int32 row = (int32)floorf((point.y - kStart + gap / 2) / kPeriod);
	if (column < 0 || column >= kColumns || row < 0 || row >= kRows)
		return 0;
	return in_rect(point, tile_rect(column, row), margin);
}


static int
inverse(int inside)
{
	return inside < 0 ? inside : 1 - inside;
}


static int
both(int a, int b)
{
	if (a == 0 || b == 0)
		return 0;
	return a < 0 || b < 0 ? -1 : 1;
}


//!	Returns whether \a which draws at \a point of the view, see in_rect().
static int
is_drawn(check which, BPoint point)
{
	switch (which) {
		case kInverseShape:
			return inverse(in_tiles(point));
		case kRotatedRect:
			return in_rect(point, kRotated);
		case kPicture:
			return in_tiles(point - kPictureOffset);
		case kInversePicture:
			return inverse(in_tiles(point - kPictureOffset));
		case kScaledPicture:
			point -= kPictureOrigin;
			return in_tiles(BPoint(point.x / kPictureScale,
				point.y / kPictureScale), 1.6 / kPictureScale);
		case kNested:
			return both(in_tiles(point), in_rect(point, kSmall));
		case kNestedInverse:
			return both(inverse(in_tiles(point)),
				inverse(in_rect(point, kSmall)));
		default:
			return in_tiles(point);
	}
}


// #pragma mark - drawing


static void
set_clip(BView* view, check which, BShape& tiles, BPicture* picture)
{
	BShape small;
	add_rect(small, kSmall);

	switch (which) {
		case kShape:
		case kLayer:
		case kOutsideLayer:
			view->ClipToShape(&tiles);
			break;
		case kInverseShape:
			view->ClipToInverseShape(&tiles);
			break;
		case kRotatedRect:
		{
			// Turned by 90 degrees, this is kRotated.
			BAffineTransform transform;
			transform.RotateBy(M_PI / 2);
			view->SetTransform(transform);
			view->ClipToRect(BRect(kRotated.top, -kRotated.right,
				kRotated.bottom, -kRotated.left));
			view->SetTransform(BAffineTransform());
			break;
		}
		case kPicture:
			view->ClipToPicture(picture, kPictureOffset);
			break;
		case kInversePicture:
			view->ClipToInversePicture(picture, kPictureOffset);
			break;
		case kScaledPicture:
			view->SetOrigin(kPictureOrigin);
			view->SetScale(kPictureScale);
			view->ClipToPicture(picture);
			view->SetScale(1);
			view->SetOrigin(B_ORIGIN);
			break;
		case kNested:
			view->ClipToShape(&tiles);
			view->ClipToShape(&small);
			break;
		case kNestedInverse:
			view->ClipToInverseShape(&tiles);
			view->ClipToInverseShape(&small);
			break;
		default:
			break;
	}
}


static void
fill(BView* view, check which, BShape& tiles)
{
	// The layer is larger than the view.
	const BRect rect = view->Bounds().InsetByCopy(-10, -10);

	view->SetHighColor(kBlack);
	switch (which) {
		case kLayer:
		case kClipInLayer:
			view->BeginLayer(255);
			if (which == kClipInLayer)
				view->ClipToShape(&tiles);
			view->FillRect(rect);
			view->EndLayer();
			break;
		case kOutsideLayer:
			view->BeginLayer(255);
			view->FillRect(view->Bounds().OffsetByCopy(100, 100));
			view->EndLayer();
			view->FillRect(rect);
			break;
		case kClipInNestedLayer:
		{
			// The inner layer covers only a corner of the view. Its clip stays
			// in effect, as there is no PushState().
			const BPoint corner = view->Bounds().LeftTop() + BPoint(2, 2);
			view->BeginLayer(255);
			view->BeginLayer(255);
			view->ClipToShape(&tiles);
			view->FillRect(BRect(corner, corner + BPoint(9, 9)));
			view->EndLayer();
			view->FillRect(rect);
			view->EndLayer();
			break;
		}
		default:
			view->FillRect(rect);
			break;
	}
}


static void
clear(BBitmap& bitmap, BView* view)
{
	view->Sync();
	memset(bitmap.Bits(), 0xff, bitmap.BitsLength());
}


//!	Returns 1 for a black pixel, 0 for a white one, and -1 for others.
static int
pixel_at(const BBitmap& bitmap, int32 x, int32 y)
{
	const uint8* pixel = (const uint8*)bitmap.Bits()
		+ y * bitmap.BytesPerRow() + x * 4;
	return pixel[1] < 8 ? 1 : pixel[1] > 247 ? 0 : -1;
}


/*!	Compares the pixels, and prints a line if some are wrong. Everything is in
	coordinates of the view.
*/
static int32
count_wrong_pixels(const BBitmap& bitmap, BView* view, check which)
{
	static const char* const kColors[] = { "gray", "white", "black" };
	const BPoint offset = view->Bounds().LeftTop() - kViewFrame.LeftTop();
	BRect frame;
	BPoint example;
	int exampleExpected = 0;
	int exampleActual = 0;
	view->Sync();
	check_server();

	int32 wrong = 0;
	for (int32 y = 0; y <= (int32)kBitmapBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBitmapBounds.right; x++) {
			int expected = 0;
			if (kViewFrame.Contains(BPoint(x, y))) {
				// the center of the pixel in the view
				expected = is_drawn(which, BPoint(x + 0.5, y + 0.5) + offset);
			}
			const int actual = pixel_at(bitmap, x, y);
			if (expected < 0 || actual == expected)
				continue;

			const BPoint point = BPoint(x, y) + offset;
			if (wrong++ == 0) {
				frame = BRect(point, point);
				example = point;
				exampleExpected = expected;
				exampleActual = actual;
			} else
				frame = frame | BRect(point, point);
		}
	}

	if (wrong > 0) {
		printf("  scrolled to (%d, %d): %d wrong pixels in (%d, %d)-(%d, %d), "
			"(%d, %d) is %s, not %s\n", (int)view->Bounds().left,
			(int)view->Bounds().top, (int)wrong, (int)frame.left,
			(int)frame.top, (int)frame.right, (int)frame.bottom,
			(int)example.x, (int)example.y, kColors[exampleActual + 1],
			kColors[exampleExpected + 1]);
	}
	return wrong;
}


static bool
run_check(BBitmap& bitmap, BView* view, check which, BShape& tiles,
	BPicture* picture, bool clipOnce)
{
	sStep = kNames[which];

	bool passed = true;
	if (clipOnce) {
		view->PushState();
		set_clip(view, which, tiles, picture);
	}
	for (int32 i = 0; i < kPlaceCount; i++) {
		view->ScrollTo(kPlaces[i]);
		clear(bitmap, view);

		view->PushState();
		if (!clipOnce)
			set_clip(view, which, tiles, picture);
		fill(view, which, tiles);
		view->PopState();

		if (count_wrong_pixels(bitmap, view, which) != 0) {
			// The nested layer is wrong there with a bad app_server.
			if (i == 0 && which != kClipInNestedLayer)
				finish(kCannotRun, "%s: wrong even without scrolling", sStep);
			passed = false;
		}
	}
	if (clipOnce)
		view->PopState();
	view->ScrollTo(B_ORIGIN);

	printf("%s, clip set %s: %s\n", sStep, clipOnce ? "once" : "at each place",
		passed ? "ok" : "WRONG");
	fflush(stdout);
	return passed;
}


/*!	Makes sure that scrolling works in a bitmap, and that filling without a
	clip reaches the view there.
*/
static void
check_scrolling(BBitmap& bitmap, BView* view)
{
	view->ScrollTo(BPoint(150, 300));
	clear(bitmap, view);
	view->SetHighColor(kBlack);
	view->FillRect(BRect(160, 320, 163, 323));
	view->Sync();
	check_server();

	const int32 left = (int32)kViewFrame.left + 10;
	const int32 top = (int32)kViewFrame.top + 20;
	if (pixel_at(bitmap, left, top) != 1
		|| pixel_at(bitmap, left + 3, top + 3) != 1
		|| pixel_at(bitmap, left - 1, top) != 0
		|| pixel_at(bitmap, left + 4, top + 3) != 0) {
		finish(kCannotRun, "the view in the bitmap doesn't scroll");
	}
	view->ScrollTo(B_ORIGIN);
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
	BApplication app("application/x-vnd.Renku-ClipScrolledTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	BBitmap bitmap(kBitmapBounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(kViewFrame, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	bitmap.AddChild(view);
	check_scrolling(bitmap, view);

	BShape tiles;
	BPicture recording;
	view->SetHighColor(kBlack);
	view->BeginPicture(&recording);
	for (int32 row = 0; row < kRows; row++) {
		for (int32 column = 0; column < kColumns; column++) {
			const BRect rect = tile_rect(column, row);
			add_rect(tiles, rect);
			BPoint points[4] = { rect.LeftTop(), rect.RightTop(),
				rect.RightBottom(), rect.LeftBottom() };
			view->FillPolygon(points, 4);
		}
	}
	BPicture* picture = view->EndPicture();
	if (picture == NULL)
		finish(kCannotRun, "cannot record a picture");

	sFailResult = kFailed;
	int failed = 0;
	for (int32 i = 0; i < kCheckCount; i++) {
		if (!run_check(bitmap, view, (check)i, tiles, picture, false))
			failed++;
		if (!run_check(bitmap, view, (check)i, tiles, picture, true))
			failed++;
	}
	bitmap.Unlock();

	finish(failed == 0 ? kPassed : kFailed, "%d of %d checks failed", failed,
		(int)kCheckCount * 2);
	return kCannotRun;
}
