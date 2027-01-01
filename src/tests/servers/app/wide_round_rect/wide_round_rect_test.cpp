/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A round rect without a radius has to be stroked like a rect. With a pen wider
	than one pixel, round rects were stroked too far outside. In a layer, parts
	of them were cut off.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <Picture.h>
#include <View.h>


enum {
	kDirect,
	kLayer,
	kPicture,
	kWayCount
};

static const char* const kWays[] = { "direct", "layer", "picture" };

enum {
	kPlain,
	kScaled,
	kTransformed,
	kViewCount
};

static const char* const kViews[] = { "", ", scaled", ", transformed" };

static const int32 kPenCount = 10;
static const int32 kSize = 180;
static const BRect kRect(30, 30, 69, 59);


static void
stroke(BView* view, bool round, bool withGradient)
{
	BGradientLinear gradient(BPoint(0, 0), BPoint(kSize, 0));
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);

	if (round && withGradient)
		view->StrokeRoundRect(kRect, 0, 0, gradient);
	else if (round)
		view->StrokeRoundRect(kRect, 0, 0);
	else if (withGradient)
		view->StrokeRect(kRect, gradient);
	else
		view->StrokeRect(kRect);
}


//!	Strokes the rect, and returns the frame of the pixels that were drawn.
static BRect
draw(BBitmap& bitmap, BView* view, int way, int viewKind, float penSize,
	bool round, bool withGradient)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	BPicture picture;
	if (way == kPicture)
		view->BeginPicture(&picture);
	view->PushState();
	view->SetPenSize(penSize);
	if (viewKind == kScaled)
		view->SetScale(2);
	else if (viewKind == kTransformed)
		view->ScaleBy(2, 2);
	if (way == kLayer)
		view->BeginLayer(255);
	stroke(view, round, withGradient);
	if (way == kLayer)
		view->EndLayer();
	view->PopState();
	if (way == kPicture) {
		view->EndPicture();
		view->DrawPicture(&picture, BPoint(0, 0));
	}
	view->Sync();

	BRect frame;
	for (int32 y = 0; y < kSize; y++) {
		const uint8* row = (const uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
		for (int32 x = 0; x < kSize; x++) {
			if (row[x * 4] != 255) {
				const BRect pixel(x, y, x, y);
				frame = frame.IsValid() ? frame | pixel : pixel;
			}
		}
	}
	return frame;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-wide_round_rect_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	int failures = 0;
	int count = 0;
	for (int i = 0; i < kWayCount * kViewCount * 2 * kPenCount; i++) {
		const int way = i / (kViewCount * 2 * kPenCount);
		const int viewKind = i / (2 * kPenCount) % kViewCount;
		const bool withGradient = i / kPenCount % 2 != 0;
		const float penSize = i % kPenCount + 1;
		// With a transform and an odd pen size, StrokeRect() is half a pixel off
		// until #2690 is merged.
		if (viewKind == kTransformed && i % 2 == 0)
			continue;

		// The rect is always drawn directly, a layer might cut off both.
		const BRect expected = draw(bitmap, view, kDirect, viewKind, penSize,
			false, withGradient);
		BBitmap rect(&bitmap);
		const BRect frame = draw(bitmap, view, way, viewKind, penSize, true,
			withGradient);

		count++;
		if (!expected.IsValid()
			|| memcmp(rect.Bits(), bitmap.Bits(), bitmap.BitsLength()) != 0) {
			printf("WRONG: %s%s%s, pen size %g: (%g, %g)-(%g, %g) instead of"
				" (%g, %g)-(%g, %g)\n", kWays[way], kViews[viewKind],
				withGradient ? ", gradient" : "", penSize, frame.left, frame.top,
				frame.right, frame.bottom, expected.left, expected.top,
				expected.right, expected.bottom);
			failures++;
		}
	}

	printf("%s: %d of %d round rects are wrong\n",
		failures == 0 ? "PASS" : "FAIL", failures, count);
	return failures == 0 ? 0 : 1;
}
