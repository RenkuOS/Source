/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Strokes ellipses and arcs that are so thin that they turn back sharply at
	their tips. The line may not reach further than half the pen size beyond the
	rect, but joins with a miter made it up to 25 pixels too long with a pen size
	of 5. In a layer, this was cut off.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <View.h>


enum {
	kEllipse,
	kArc,
	kShapeCount
};

static const char* const kShapes[] = { "ellipse", "arc" };

static const int32 kSize = 220;


//!	Returns the frame of the pixels that were drawn.
static BRect
draw(BBitmap& bitmap, BView* view, int shape, BRect rect, float penSize,
	bool withGradient, bool layer)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	BGradientLinear gradient(BPoint(0, 0), BPoint(kSize, 0));
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);

	view->PushState();
	view->SetPenSize(penSize);
	if (layer)
		view->BeginLayer(255);
	if (shape == kEllipse && withGradient)
		view->StrokeEllipse(rect, gradient);
	else if (shape == kEllipse)
		view->StrokeEllipse(rect);
	else if (withGradient)
		view->StrokeArc(rect, 90, 360, gradient);
	else
		view->StrokeArc(rect, 90, 360);
	if (layer)
		view->EndLayer();
	view->PopState();
	view->Sync();

	BRect frame;
	for (int32 y = 0; y < kSize; y++) {
		const uint8* row = (const uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
		for (int32 x = 0; x < kSize; x++) {
			if (row[x * 4] < 250) {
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
	BApplication app("application/x-vnd.RenkuOS-thin_ellipses_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	const int kPenCount = 10;
	const int kThicknessCount = 4;

	int failures = 0;
	int count = 0;
	for (int i = 0; i < kShapeCount * 2 * 2 * 2 * kThicknessCount * kPenCount; i++) {
		const float penSize = i % kPenCount + 1;
		const int thickness = i / kPenCount % kThicknessCount;
		int rest = i / kPenCount / kThicknessCount;
		const bool layer = rest % 2 != 0;
		const bool upright = rest / 2 % 2 != 0;
		const bool withGradient = rest / 4 % 2 != 0;
		const int shape = rest / 8;

		const BRect rect = upright
			? BRect(100, 50, 100 + thickness, 169)
			: BRect(50, 100, 169, 100 + thickness);
		const BRect frame = draw(bitmap, view, shape, rect, penSize,
			withGradient, layer);

		// one pixel more is for smooth edges
		const float extent = penSize / 2 + 1;
		count++;
		if (!frame.IsValid() || !rect.InsetByCopy(-extent, -extent).Contains(frame)
			|| !frame.InsetByCopy(-1, -1).Contains(rect)) {
			printf("WRONG: %s%s%s, pen size %g: (%g, %g)-(%g, %g) for"
				" (%g, %g)-(%g, %g)\n", kShapes[shape],
				withGradient ? ", gradient" : "", layer ? ", layer" : "",
				penSize, frame.left, frame.top, frame.right, frame.bottom,
				rect.left, rect.top, rect.right, rect.bottom);
			failures++;
		}
	}

	printf("%s: %d of %d shapes are wrong\n",
		failures == 0 ? "PASS" : "FAIL", failures, count);
	return failures == 0 ? 0 : 1;
}
