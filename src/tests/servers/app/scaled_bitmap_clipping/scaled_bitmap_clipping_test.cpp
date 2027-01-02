/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The visible part of a scaled bitmap has to look the same as without clipping.
	When the left or top edge of the bitmap was between two pixels, and left of or
	above the clipping, app_server used an index past the end of its list for the
	last column or row. It drew anything, or crashed.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run. If app_server crashes,
	the test is stopped by SIGALRM.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Region.h>
#include <View.h>


static const int32 kSize = 64;
static const int32 kSourceWidth = 10;
static const int32 kSourceHeight = 8;


int
main()
{
	alarm(60);
	BApplication app("application/x-vnd.RenkuOS-scaled_bitmap_clipping_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	BBitmap source(BRect(0, 0, kSourceWidth - 1, kSourceHeight - 1), B_RGB32);
	if (bitmap.InitCheck() != B_OK || source.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	for (int32 y = 0; y < kSourceHeight; y++) {
		uint32* row = (uint32*)((uint8*)source.Bits() + y * source.BytesPerRow());
		for (int32 x = 0; x < kSourceWidth; x++)
			row[x] = 0xff000000 | (x * 20) << 16 | (y * 25) << 8 | 60;
	}

	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, B_SUBPIXEL_PRECISE);
	bitmap.AddChild(view);
	bitmap.Lock();

	int failures = 0;
	int count = 0;
	for (int i = 0; i < 2 * 4 * 4 * 20; i++) {
		const bool bilinear = i % 2 != 0;
		const float left = 2 + i / 2 % 4 * 0.25;
		const float top = 3 + i / 8 % 4 * 0.25;
		const int32 clipLeft = 4 + i / 32;
		const BRect clip(clipLeft, clipLeft + 1, clipLeft + 1 + i / 32 % 7,
			clipLeft + 1 + i / 32 % 5);
		// 4 times the size
		const BRect destination(left, top, left + kSourceWidth * 4 - 1,
			top + kSourceHeight * 4 - 1);
		const uint32 options = bilinear ? B_FILTER_BITMAP_BILINEAR : 0;

		memset(bitmap.Bits(), 255, bitmap.BitsLength());
		view->DrawBitmap(&source, source.Bounds(), destination, options);
		view->Sync();
		BBitmap whole(&bitmap);

		memset(bitmap.Bits(), 255, bitmap.BitsLength());
		BRegion region(clip);
		view->ConstrainClippingRegion(&region);
		view->DrawBitmap(&source, source.Bounds(), destination, options);
		view->ConstrainClippingRegion(NULL);
		view->Sync();

		int different = 0;
		for (int32 y = (int32)clip.top; y <= (int32)clip.bottom; y++) {
			const int32 offset = y * bitmap.BytesPerRow() + clipLeft * 4;
			for (int32 x = 0; x <= clip.IntegerWidth(); x++) {
				if (memcmp((uint8*)bitmap.Bits() + offset + x * 4,
						(uint8*)whole.Bits() + offset + x * 4, 3) != 0) {
					different++;
				}
			}
		}

		count++;
		if (different != 0) {
			printf("WRONG: %s at %g, %g, clipping (%g, %g)-(%g, %g): %d pixels"
				" differ\n", bilinear ? "bilinear" : "nearest neighbor", left, top,
				clip.left, clip.top, clip.right, clip.bottom, different);
			failures++;
		}
	}

	printf("%s: %d of %d bitmaps are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
