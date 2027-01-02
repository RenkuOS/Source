/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Strokes shapes on whole pixels, once as they are and once in a view with a
	transform that keeps whole pixels whole. The second picture has to be the
	first one, moved, turned or larger. StrokeRect() and StrokePolygon() used
	to be half a pixel off with any transform.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <View.h>


enum shape {
	kRect,
	kGradientRect,
	kPolygon,
	kGradientPolygon,
	// The others are not exact when they are turned or scaled.
	kOpenPolygon,
	kRoundRect,
	kEllipse,
	kTriangle,
	kUprightLine,
	kLevelLine,
	kFilledRect,
	kShapeCount
};

static const char* const kNames[] = {
	"StrokeRect", "StrokeRect with a gradient", "StrokePolygon",
	"StrokePolygon with a gradient", "StrokePolygon, open", "StrokeRoundRect",
	"StrokeEllipse", "StrokeTriangle", "StrokeLine, upright",
	"StrokeLine, level", "FillRect"
};

static const float kPenSizes[] = { 1, 1.5, 2, 3, 4 };
static const int32 kPenSizeCount = sizeof(kPenSizes) / sizeof(kPenSizes[0]);

static const int32 kSize = 200;


//!	Draws into a white bitmap.
static void
draw(BBitmap* bitmap, BView* view, int shape, float penSize, drawing_mode mode,
	const BAffineTransform& transform)
{
	memset(bitmap->Bits(), 255, bitmap->BitsLength());

	view->PushState();
	view->SetTransform(transform);
	view->SetHighColor(0, 0, 0);
	view->SetPenSize(penSize);
	view->SetDrawingMode(mode);

	const BRect rect(20, 20, 60, 50);
	const BPoint points[] = { rect.LeftTop(), rect.RightTop(),
		rect.RightBottom(), rect.LeftBottom() };
	BGradientLinear gradient(rect.LeftTop(), rect.RightTop());
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);

	switch (shape) {
		case kRect:
			view->StrokeRect(rect);
			break;
		case kGradientRect:
			view->StrokeRect(rect, gradient);
			break;
		case kPolygon:
			view->StrokePolygon(points, 4);
			break;
		case kGradientPolygon:
			view->StrokePolygon(points, 4, true, gradient);
			break;
		case kOpenPolygon:
			view->StrokePolygon(points, 4, false);
			break;
		case kRoundRect:
			view->StrokeRoundRect(rect, 5, 5);
			break;
		case kEllipse:
			view->StrokeEllipse(rect);
			break;
		case kTriangle:
			view->StrokeTriangle(points[0], points[1], points[2]);
			break;
		case kUprightLine:
			view->StrokeLine(points[0], points[3]);
			break;
		case kLevelLine:
			view->StrokeLine(points[0], points[1]);
			break;
		case kFilledRect:
			view->FillRect(rect);
			break;
	}

	view->PopState();
	view->Sync();
}


/*!	Returns whether \a bitmap shows \a original with the transform, and prints
	the first difference.
*/
static bool
compare(const BBitmap& bitmap, const BBitmap& original,
	const BAffineTransform& transform)
{
	static const uint8 kWhite[] = { 255, 255, 255 };

	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			double originalX = x + 0.5;
			double originalY = y + 0.5;
			transform.ApplyInverse(&originalX, &originalY);
			const int32 column = (int32)floor(originalX);
			const int32 row = (int32)floor(originalY);

			const uint8* is = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4;
			const uint8* should = kWhite;
			if (column >= 0 && column < kSize && row >= 0 && row < kSize) {
				should = (const uint8*)original.Bits()
					+ row * original.BytesPerRow() + column * 4;
			}
			if (memcmp(is, should, 3) != 0) {
				printf("  pixel %d, %d is (%d, %d, %d), expected "
					"(%d, %d, %d)\n", (int)x, (int)y, is[2], is[1], is[0],
					should[2], should[1], should[0]);
				return false;
			}
		}
	}
	return true;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-stroke_transformed_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	BBitmap original(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || original.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmaps\n");
		return 2;
	}

	BView* view = new BView(bounds, "transformed", B_FOLLOW_NONE, 0);
	BView* originalView = new BView(bounds, "original", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	original.AddChild(originalView);
	bitmap.Lock();
	original.Lock();

	const struct {
		const char*			name;
		BAffineTransform	transform;
		bool				translation;
	} kTransforms[] = {
		{ "moved by 1, 0", BAffineTransform(1, 0, 0, 1, 1, 0), true },
		{ "moved by 0, 1", BAffineTransform(1, 0, 0, 1, 0, 1), true },
		{ "moved by -3, -5", BAffineTransform(1, 0, 0, 1, -3, -5), true },
		{ "scaled by 2", BAffineTransform(2, 0, 0, 2, 0, 0), false },
		{ "scaled by 3", BAffineTransform(3, 0, 0, 3, 0, 0), false },
		{ "turned by 90 degrees", BAffineTransform(0, 1, -1, 0, 100, 0),
			false }
	};
	static const int kTransformCount
		= sizeof(kTransforms) / sizeof(kTransforms[0]);
	static const drawing_mode kModes[] = { B_OP_COPY, B_OP_ALPHA };

	int failures = 0;
	int count = 0;
	for (int i = 0; i < kShapeCount * kPenSizeCount * 2; i++) {
		const int shape = i / 2 / kPenSizeCount;
		const float penSize = kPenSizes[i / 2 % kPenSizeCount];
		const drawing_mode mode = kModes[i % 2];
		draw(&original, originalView, shape, penSize, mode,
			BAffineTransform());

		for (int j = 0; j < kTransformCount; j++) {
			if (!kTransforms[j].translation
				&& (shape >= kOpenPolygon || penSize != floorf(penSize))) {
				continue;
			}
			draw(&bitmap, view, shape, penSize, mode,
				kTransforms[j].transform);
			count++;
			if (!compare(bitmap, original, kTransforms[j].transform)) {
				printf("WRONG: %s, pen size %g, %s, %s\n", kNames[shape],
					penSize, mode == B_OP_COPY ? "B_OP_COPY" : "B_OP_ALPHA",
					kTransforms[j].name);
				failures++;
			}
		}
	}

	printf("%s: %d of %d pictures are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
