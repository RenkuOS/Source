/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Strokes rects that are only one pixel wide or high. They have to cover what
	the outline of any other rect does: the rect extended by half the pen size,
	and nothing beyond it. They used to have stray pixels or half covered ends,
	and a single pixel was often missing.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <View.h>


static const int32 kSize = 80;

// With subpixel antialiasing, B_OP_ALPHA may be off by one level next to edges.
static const int kTolerance = 1;

static const struct {
	const char*	name;
	BRect		rect;
} kRects[] = {
	{ "one pixel wide", BRect(20, 20, 20, 50) },
	{ "one pixel high", BRect(20, 20, 50, 20) },
	{ "one pixel", BRect(20, 20, 20, 20) },
	{ "one pixel high, right < left", BRect(50, 20, 20, 20) },
	{ "one pixel wide, bottom < top", BRect(20, 50, 20, 20) },
	// for comparison
	{ "two pixels wide", BRect(20, 20, 21, 50) },
	{ "three pixels wide", BRect(20, 20, 22, 50) },
	{ "wide", BRect(20, 20, 50, 40) },
	{ "wide, right < left", BRect(50, 20, 20, 40) }
};

enum {
	kCopy,
	kCopyLowColor,
	kOver,
	kAlpha,
	kGradient,
	kMoved,
	kKindCount
};

static const char* const kKinds[] = { "B_OP_COPY", "B_OP_COPY, low color",
	"B_OP_OVER", "B_OP_ALPHA", "gradient", "moved by a transform" };


static void
draw(BView* view, BRect rect, int kind, float penSize)
{
	view->PushState();
	view->SetHighColor(0, 0, 0);
	view->SetPenSize(penSize);
	switch (kind) {
		case kCopy:
			view->StrokeRect(rect);
			break;
		case kCopyLowColor:
			view->SetHighColor(255, 0, 0);
			view->SetLowColor(0, 0, 0);
			view->StrokeRect(rect, B_SOLID_LOW);
			break;
		case kOver:
			view->SetDrawingMode(B_OP_OVER);
			view->StrokeRect(rect);
			break;
		case kAlpha:
			view->SetDrawingMode(B_OP_ALPHA);
			view->StrokeRect(rect);
			break;
		case kGradient:
		{
			BGradientLinear gradient(BPoint(0, 0), BPoint(kSize, 0));
			gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
			gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);
			view->StrokeRect(rect, gradient);
			break;
		}
		case kMoved:
			view->SetTransform(BAffineTransform(1, 0, 0, 1, 5, 3));
			view->StrokeRect(rect.OffsetByCopy(-5, -3));
			break;
	}
	view->PopState();
	view->Sync();
}


/*!	Returns whether the bitmap shows the black outline of the \a rect on white,
	and prints the first wrong pixel.
*/
static bool
check(const BBitmap& bitmap, BRect rect, int32 penSize)
{
	const int32 left = (int32)min_c(rect.left, rect.right) - penSize / 2;
	const int32 top = (int32)min_c(rect.top, rect.bottom) - penSize / 2;
	const int32 right
		= (int32)max_c(rect.left, rect.right) + (penSize - 1) / 2;
	const int32 bottom
		= (int32)max_c(rect.top, rect.bottom) + (penSize - 1) / 2;

	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			const bool inside = x >= left && x <= right && y >= top
				&& y <= bottom;
			const bool hole = x >= left + penSize && x <= right - penSize
				&& y >= top + penSize && y <= bottom - penSize;
			const uint8 expected = inside && !hole ? 0 : 255;
			const uint8* pixel = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4;
			if (abs(pixel[0] - expected) > kTolerance
				|| abs(pixel[1] - expected) > kTolerance
				|| abs(pixel[2] - expected) > kTolerance) {
				printf("  pixel %d, %d is (%d, %d, %d), expected %d\n", (int)x,
					(int)y, pixel[2], pixel[1], pixel[0], expected);
				return false;
			}
		}
	}
	return true;
}


/*!	Strokes a single pixel with round joins, much enlarged, and returns whether
	that is a circle, as smooth as one drawn at that size.
*/
static bool
check_round_joins(BView* view, const BBitmap& bitmap, bool withGradient)
{
	const float kScale = 16;
	const float kPenSize = 4;
	const float kRadius = kScale * kPenSize / 2;
	const float kCenter = kSize / 2;

	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	view->PushState();
	view->SetHighColor(0, 0, 0);
	view->SetPenSize(kPenSize);
	view->SetLineMode(B_ROUND_CAP, B_ROUND_JOIN);
	view->SetTransform(BAffineTransform(kScale, 0, 0, kScale, kCenter,
		kCenter));
	if (withGradient) {
		BGradientLinear gradient(BPoint(0, 0), BPoint(kSize, 0));
		gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
		gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);
		view->StrokeRect(BRect(0, 0, 0, 0), gradient);
	} else
		view->StrokeRect(BRect(0, 0, 0, 0));
	view->PopState();
	view->Sync();

	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			// Pixels on the edge can have any color.
			const float distance = hypotf(x + 0.5 - kCenter, y + 0.5 - kCenter);
			if (fabsf(distance - kRadius) <= 1.3)
				continue;

			const int expected = distance < kRadius ? 0 : 255;
			const uint8* pixel = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4;
			if (abs(pixel[1] - expected) > kTolerance) {
				printf("  pixel %d, %d is %d, expected %d\n", (int)x, (int)y,
					pixel[1], expected);
				return false;
			}
		}
	}
	return true;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-stroke_thin_rects_test");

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
	for (size_t i = 0; i < sizeof(kRects) / sizeof(kRects[0]); i++) {
		for (int kind = 0; kind < kKindCount; kind++) {
			for (int32 penSize = 1; penSize <= 3; penSize++) {
				// Where a transform puts odd pen sizes is another matter, see
				// stroke_transformed_test.
				if (kind == kMoved && penSize % 2 != 0)
					continue;

				memset(bitmap.Bits(), 255, bitmap.BitsLength());
				draw(view, kRects[i].rect, kind, penSize);
				count++;
				if (!check(bitmap, kRects[i].rect, penSize)) {
					printf("WRONG: %s, %s, pen size %d\n", kRects[i].name,
						kKinds[kind], (int)penSize);
					failures++;
				}
			}
		}
	}

	for (int i = 0; i < 2; i++) {
		count++;
		if (!check_round_joins(view, bitmap, i == 1)) {
			printf("WRONG: enlarged round joins%s\n", i == 1 ? ", gradient" : "");
			failures++;
		}
	}

	printf("%s: %d of %d pictures are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
