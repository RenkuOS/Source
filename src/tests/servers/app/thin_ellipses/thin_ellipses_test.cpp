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

	Round joins with a tiny angle may not reach further either when the miter
	limit is low. Those were up to 4 pixels too long.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <Shape.h>
#include <View.h>


enum {
	kEllipse,
	kArc,
	kShapeCount,

	kRoundShape = kShapeCount,
	kBevelShape,
	kKindCount
};

static const char* const kShapes[] = { "ellipse", "arc",
	"shape with round joins", "shape with bevel joins" };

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


/*!	Returns how many pixels are more than half the pen size away from an ellipse
	of 55x17 pixels, which is stroked with a low miter limit.
*/
static int
count_far_pixels(BBitmap& bitmap, BView* view, int kind, float penSize,
	float miterLimit)
{
	const int kPointCount = 400;
	const BRect rect(80, 100, 135, 117);
	BPoint points[kPointCount];
	BShape outline;
	for (int i = 0; i < kPointCount; i++) {
		const double angle = i * 2 * M_PI / kPointCount;
		points[i].Set(107.5 + 27.5 * cos(angle), 108.5 + 8.5 * sin(angle));
		if (i == 0)
			outline.MoveTo(points[i]);
		else
			outline.LineTo(points[i]);
	}
	outline.Close();

	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	view->PushState();
	view->SetPenSize(penSize);
	view->SetLineMode(B_BUTT_CAP, kind == kBevelShape ? B_BEVEL_JOIN
		: kind == kRoundShape ? B_ROUND_JOIN : B_MITER_JOIN, miterLimit);
	if (kind == kEllipse)
		view->StrokeEllipse(rect);
	else if (kind == kArc)
		view->StrokeArc(rect, 90, 360);
	else {
		view->MovePenTo(0, 0);
		view->StrokeShape(&outline);
	}
	view->PopState();
	view->Sync();

	// one pixel more is for smooth edges, and one for the moves to whole pixels
	const float extent = penSize / 2 + 2;
	int count = 0;
	for (int32 y = 0; y < kSize; y++) {
		const uint8* row = (const uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
		for (int32 x = 0; x < kSize; x++) {
			if (row[x * 4] >= 250)
				continue;
			bool found = false;
			for (int i = 0; i < kPointCount && !found; i++)
				found = hypot(points[i].x - x, points[i].y - y) <= extent;
			if (!found)
				count++;
		}
	}
	return count;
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

	static const float kPenSizes[] = { 1, 2, 5, 12, 20, 33 };
	static const float kMiterLimits[] = { 0, 1, 1.01, 10 };
	for (int i = 0; i < kKindCount * 6 * 4; i++) {
		const int kind = i / 6 / 4;
		const float penSize = kPenSizes[i / 4 % 6];
		const float miterLimit = kMiterLimits[i % 4];
		const int far = count_far_pixels(bitmap, view, kind, penSize, miterLimit);
		count++;
		if (far != 0) {
			printf("WRONG: %s, pen size %g, miter limit %g: %d pixels are too far"
				" away\n", kShapes[kind], penSize, miterLimit, far);
			failures++;
		}
	}

	printf("%s: %d of %d shapes are wrong\n",
		failures == 0 ? "PASS" : "FAIL", failures, count);
	return failures == 0 ? 0 : 1;
}
