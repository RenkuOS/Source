/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file pattern_alpha_test.cpp
	\brief Tests that patterns are drawn as opaque as their colors.

	Fills with a pattern in B_OP_ALPHA, for every alpha and with edges that
	cover only a part of a pixel, and compares the pixels with the formula.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <View.h>


static const int32 kCellWidth = 4;


int
main()
{
	BApplication app("application/x-vnd.Renku-PatternAlphaTest");

	// Covered parts of a pixel, in 1/256. Times an alpha of 17, 15, 5, 3 or 1,
	// these are 255, once taken for the product of two full values.
	const int32 kCovers[] = { 15, 17, 51, 85, 255, 256 };
	const int32 kCoverCount = 6;

	BBitmap bitmap(BRect(0, 0, 256 * kCellWidth - 1, kCoverCount - 1),
		B_BITMAP_ACCEPTS_VIEWS, B_RGB32);
	BView* view = new BView(bitmap.Bounds(), "view", B_FOLLOW_NONE,
		B_SUBPIXEL_PRECISE);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock()) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	bitmap.AddChild(view);
	memset(bitmap.Bits(), 0, bitmap.BitsLength());

	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
	for (int32 alpha = 0; alpha < 256; alpha++) {
		view->SetHighColor(255, 255, 255, alpha);
		view->SetLowColor(255, 255, 255, alpha);
		for (int32 y = 0; y < kCoverCount; y++) {
			const float left = alpha * kCellWidth;
			const float right = left + kCellWidth;
			const float top = y + 1 - kCovers[y] / 256.0f;
			const BPoint points[] = { BPoint(left, top), BPoint(right, top),
				BPoint(right, y + 1), BPoint(left, y + 1) };
			view->FillPolygon(points, 4, B_MIXED_COLORS);
		}
	}
	view->Sync();

	int32 wrong = 0;
	for (int32 y = 0; y < kCoverCount; y++) {
		for (int32 x = 0; x < 256 * kCellWidth; x++) {
			const uint32 pixel = *(const uint32*)((const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4);
			const uint8 green = pixel >> 8;
			const int32 alpha = x / kCellWidth;
			const double expected = alpha * kCovers[y] / 256.0;
			if (fabs(green - expected) <= 4)
				continue;
			if (x % kCellWidth == 0) {
				printf("alpha %d, %d/256 covered: %d instead of %.0f\n",
					(int)alpha, (int)kCovers[y], green, expected);
			}
			wrong++;
		}
	}
	bitmap.Unlock();

	printf("%s: %d pixels wrong\n", wrong == 0 ? "PASS" : "FAIL", (int)wrong);
	return wrong == 0 ? 0 : 1;
}
