/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file scaled_view_bitmap_test.cpp
	\brief Tests that view bitmaps are scaled, also when they are tiled.

	Shows a small bitmap at its size, enlarged, and made smaller, with each way
	of tiling, and compares every pixel on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>


static const int32 kSize = 100;
static const int32 kBitmapSize = 8;
static const uint32 kBlue = 0x0000ff;
static const BPoint kPlace(20, 12);
static const char* const kTiling[] = { "not tiled", "tiled in x", "tiled in y",
	"tiled in both directions" };


static bool
read_screen(BBitmap& bitmap, BRect frame)
{
	snooze(200000);
	return BScreen().ReadBitmap(&bitmap, false, &frame) == B_OK;
}


//!	\a a modulo \a b, but never negative.
static int32
tile_offset(int32 a, int32 b)
{
	return (a % b + b) % b;
}


int
main()
{
	alarm(60);
	BApplication app("application/x-vnd.RenkuOS-scaled_view_bitmap_test");

	BBitmap bitmap(BRect(0, 0, kBitmapSize - 1, kBitmapSize - 1), B_RGB32);
	uint32* bits = (uint32*)bitmap.Bits();
	for (int32 i = 0; i < kBitmapSize * kBitmapSize; i++)
		bits[i] = 0xff000000 | (i * 1000 + 0x400000);

	const BRect frame(100, 100, 99 + kSize, 99 + kSize);
	BWindow* window = new BWindow(frame, "scaled view bitmap",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* view = new BView(frame.OffsetToCopy(B_ORIGIN), "view",
		B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(0, 0, 255);
	window->AddChild(view);
	window->Show();

	BBitmap screen(frame.OffsetToCopy(B_ORIGIN), B_RGB32);
	if (!read_screen(screen, frame)
		|| (*(const uint32*)screen.Bits() & 0xffffff) != kBlue) {
		printf("CANNOT RUN: the window can't be seen\n");
		_exit(2);
	}

	static const int32 kShownSizes[][2] = { { kBitmapSize, kBitmapSize },
		{ 2 * kBitmapSize, 2 * kBitmapSize }, { 3 * kBitmapSize, kBitmapSize },
		{ kBitmapSize / 2, kBitmapSize / 2 } };
	const int sizes = sizeof(kShownSizes) / sizeof(kShownSizes[0]);
	int failures = 0;
	for (int i = 0; i < sizes; i++) {
		const int32 width = kShownSizes[i][0];
		const int32 height = kShownSizes[i][1];
		for (uint32 tiling = 0; tiling <= B_TILE_BITMAP; tiling++) {
			window->Lock();
			view->SetViewBitmap(&bitmap, bitmap.Bounds(),
				BRect(kPlace, kPlace + BPoint(width - 1, height - 1)),
				B_FOLLOW_LEFT_TOP, tiling);
			view->Invalidate();
			window->UpdateIfNeeded();
			window->Sync();
			window->Unlock();
			if (!read_screen(screen, frame)) {
				printf("CANNOT RUN: can't read the screen\n");
				_exit(2);
			}

			int different = 0;
			for (int32 y = 0; y < kSize; y++) {
				const uint32* row = (const uint32*)((const uint8*)screen.Bits()
					+ y * screen.BytesPerRow());
				for (int32 x = 0; x < kSize; x++) {
					const int32 left = x - (int32)kPlace.x;
					const int32 top = y - (int32)kPlace.y;
					uint32 expected = kBlue;
					if (((tiling & B_TILE_BITMAP_X) != 0
							|| (left >= 0 && left < width))
						&& ((tiling & B_TILE_BITMAP_Y) != 0
							|| (top >= 0 && top < height))) {
						expected = bits[tile_offset(top, height) * kBitmapSize
								/ height * kBitmapSize
							+ tile_offset(left, width) * kBitmapSize / width]
							& 0xffffff;
					}
					if ((row[x] & 0xffffff) != expected)
						different++;
				}
			}
			printf("%dx%d shown at %dx%d, %s: %d pixels wrong\n",
				(int)kBitmapSize, (int)kBitmapSize, (int)width, (int)height,
				kTiling[tiling], different);
			if (different > 0)
				failures++;
		}
	}

	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, sizes * 4);
	fflush(stdout);
	_exit(failures == 0 ? 0 : 1);
}
