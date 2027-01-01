/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	When the origin is moved by whole pixels, everything has to move by the same
	number of pixels. With a transform or a pattern, it was off by up to one pixel
	when the origin was negative and not a whole number.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


enum {
	kSetTransform,
	kTranslate,
	kScale,
	kRotate,
	kPopState,
	kPattern,
	kChangeCount
};

static const char* const kChanges[] = { "SetTransform()", "TranslateBy()",
	"ScaleBy()", "RotateBy()", "transform and PopState()", "pattern" };

static const int32 kSize = 160;
static const BPoint kMove(70, 60);


static void
draw(BView* view, int change)
{
	BAffineTransform transform;
	transform.ScaleBy(0.5);

	view->PushState();
	if (change == kSetTransform || change == kPopState)
		view->SetTransform(transform);
	else if (change == kTranslate) {
		// only the scale shows where the transform starts
		view->SetTransform(transform);
		view->TranslateBy(3, 2);
	} else if (change == kScale)
		view->ScaleBy(0.5, 0.5);
	else if (change == kRotate)
		view->RotateBy(0.5);
	if (change == kPopState) {
		view->PushState();
		view->SetTransform(BAffineTransform());
		view->PopState();
	}

	const pattern kStripes = { { 0xcc, 0x66, 0x33, 0x99, 0xcc, 0x66, 0x33,
		0x99 } };
	view->FillRect(BRect(90, 40, 150, 120), change == kPattern
		? kStripes : B_SOLID_HIGH);
	if (change != kPattern)
		view->StrokeLine(BPoint(80, 130), BPoint(150, 150));
	view->PopState();
}


static void
draw_at(BBitmap& bitmap, BView* view, int change, bool inPicture, BPoint origin)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	BPicture picture;
	if (inPicture)
		view->BeginPicture(&picture);
	view->PushState();
	view->SetOrigin(origin);
	draw(view, change);
	view->PopState();
	if (inPicture) {
		view->EndPicture();
		view->DrawPicture(&picture, BPoint(0, 0));
	}
	view->Sync();
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-transform_origin_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	// these are positive, and negative after the move
	static const BPoint kOrigins[] = { BPoint(40, 30), BPoint(40.5, 30),
		BPoint(40, 30.25), BPoint(40.75, 30.5) };
	const int kOriginCount = sizeof(kOrigins) / sizeof(kOrigins[0]);

	int failures = 0;
	int count = 0;
	// the last one, a pattern in a picture, is left out
	for (int i = 0; i < (2 * kChangeCount - 1) * kOriginCount; i++) {
		const BPoint origin = kOrigins[i % kOriginCount];
		const int change = i / kOriginCount % kChangeCount;
		const bool inPicture = i / kOriginCount / kChangeCount != 0;

		draw_at(bitmap, view, change, inPicture, origin);
		BBitmap expected(bitmap);
		draw_at(bitmap, view, change, inPicture, origin - kMove);

		int different = 0;
		int drawn = 0;
		for (int32 y = 0; y < kSize - kMove.y; y++) {
			const uint8* a = (const uint8*)expected.Bits()
				+ (int32)(y + kMove.y) * expected.BytesPerRow()
				+ (int32)kMove.x * 4;
			const uint8* b = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow();
			for (int32 x = 0; x < (kSize - kMove.x) * 4; x++) {
				if (abs(a[x] - b[x]) > 2)
					different++;
				if (x % 4 == 1 && a[x] != 255)
					drawn++;
			}
		}
		count++;
		if (different != 0 || drawn < 100) {
			printf("WRONG: %s%s, origin (%g, %g) instead of (%g, %g): %d values"
				" differ, %d pixels are drawn\n", kChanges[change],
				inPicture ? " in a picture" : "", origin.x - kMove.x,
				origin.y - kMove.y, origin.x, origin.y, different, drawn);
			failures++;
		}
	}

	printf("%s: %d of %d cases are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
