/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A pen size below 1 that is set before a picture has to draw the same line in
	the picture as without one: the pen size times the scale, but at least one
	pixel. The picture recorded 1 instead, and the line grew with the scale.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


enum {
	kDirect,
	kLayer,
	kPenBeforePicture,
	kPenInPicture,
	kAllInPicture,
	kWayCount
};

static const char* const kWays[] = { "no picture", "pen size set before a layer",
	"pen size set before a picture", "pen size set in a picture",
	"pen size and scale set in a picture" };

static const int32 kSize = 200;


//!	Draws a horizontal line, returns how many pixels it is thick.
static float
draw_line(BBitmap& bitmap, BView* view, int way, float penSize, float scale)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	BPicture picture;
	view->PushState();
	if (way == kAllInPicture)
		view->BeginPicture(&picture);
	view->SetScale(scale);
	if (way == kPenInPicture)
		view->BeginPicture(&picture);
	view->SetPenSize(penSize);
	if (way == kPenBeforePicture)
		view->BeginPicture(&picture);
	if (way == kLayer)
		view->BeginLayer(255);
	view->StrokeLine(BPoint(5, 20), BPoint(35, 20));
	if (way == kLayer)
		view->EndLayer();
	if (way >= kPenBeforePicture)
		view->EndPicture();
	view->PopState();
	if (way >= kPenBeforePicture)
		view->DrawPicture(&picture, BPoint(0, 0));
	view->Sync();

	const int32 x = (int32)(20 * scale);
	int32 sum = 0;
	for (int32 y = 0; y < kSize; y++) {
		const uint8* row = (const uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
		sum += 255 - row[x * 4 + 1];
	}
	return sum / 255.0f;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-picture_pen_size_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	static const float kPenSizes[] = { 0, 0.25, 0.5, 0.75, 1, 1.5, 2, 3 };
	static const float kScales[] = { 0.5, 1, 2, 3, 4 };
	const int kPenSizeCount = sizeof(kPenSizes) / sizeof(kPenSizes[0]);
	const int kScaleCount = sizeof(kScales) / sizeof(kScales[0]);

	int failures = 0;
	int count = 0;
	for (int i = 0; i < kWayCount * kScaleCount * kPenSizeCount; i++) {
		const float penSize = kPenSizes[i % kPenSizeCount];
		const float scale = kScales[i / kPenSizeCount % kScaleCount];
		const int way = i / kPenSizeCount / kScaleCount;

		const float expected = max_c(penSize * scale, 1.0f);
		const float thickness = draw_line(bitmap, view, way, penSize, scale);
		count++;
		if (fabsf(thickness - expected) > 0.05) {
			printf("WRONG: %s, pen size %g, scale %g: %.2f pixels instead of"
				" %g\n", kWays[way], penSize, scale, thickness, expected);
			failures++;
		}
	}

	// nothing was pushed, this only makes PenSize() ask app_server
	view->SetPenSize(0.5);
	view->PopState();
	count++;
	if (view->PenSize() != 0.5) {
		printf("WRONG: PenSize() returns %g instead of 0.5\n", view->PenSize());
		failures++;
	}

	printf("%s: %d of %d checks failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
