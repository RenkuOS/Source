/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file composite_subpixel_test.cpp
	\brief Tests that the B_ALPHA_COMPOSITE_* functions draw smooth edges with
		LCD smoothing, too.

	For every function, an ellipse, a diagonal line, a rect and text are drawn
	with and without LCD smoothing. These functions use one cover per pixel, so
	the shapes must look the same but for rounding. Text has glyph pictures of
	its own for LCD smoothing, whose covers are spread over the neighbours. For
	text the change of all pixels together must be about the same.

	The user's setting is restored at the end. Everything is drawn into a
	bitmap, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpix);
status_t get_subpixel_antialiasing(bool* subpix);


static const char* kNames[] = {
	"SOURCE_IN", "SOURCE_OUT", "SOURCE_ATOP", "DESTINATION_OVER",
	"DESTINATION_IN", "DESTINATION_OUT", "DESTINATION_ATOP", "XOR", "CLEAR",
	"DIFFERENCE", "LIGHTEN", "DARKEN"
};
	// in the order of the constants, from B_ALPHA_COMPOSITE_SOURCE_IN on

static const int32 kWidth = 128;
static const int32 kHeight = 128;
static const int32 kTextTop = 96;
	// the text is below this row, the shapes are above

// Dark enough that no sum of two colors exceeds 255.
static const rgb_color kHigh = { 120, 30, 90, 128 };
static const uint8 kBackground[4] = { 20, 100, 60, 160 };

// The cover of a pixel may differ by 2, and the operators round twice.
static const int32 kShapeTolerance = 4;
static const int32 kTextTolerance = 15;
	// in percent


struct Image {
	uint8	pixels[kHeight][kWidth][4];
};


static void
draw(BBitmap& bitmap, BView* view, int32 function, bool subpixel, Image& image)
{
	set_subpixel_antialiasing(subpixel);
	// The reply comes after the change, which has no reply of its own.
	bool current;
	get_subpixel_antialiasing(&current);

	uint8* bits = (uint8*)bitmap.Bits();
	for (size_t i = 0; i < sizeof(Image); i++)
		bits[i] = kBackground[i % 4];

	view->SetBlendingMode(B_PIXEL_ALPHA, (alpha_function)function);
	view->FillEllipse(BRect(4, 4, 57, 40));
	view->SetPenSize(3.5);
	view->StrokeLine(BPoint(70, 6), BPoint(120, 51));
	view->FillRect(BRect(10, 60, 49, 79));
	view->DrawString("Smooth edges", BPoint(5, 118));
	view->Sync();

	// The bitmap has no padding, as a row has a multiple of 4 bytes.
	memcpy(&image, bits, sizeof(image));
}


/*!	The sum of all differences to the background. */
static int32
change(const Image& image, int32 top, int32 bottom)
{
	int32 sum = 0;
	for (int32 y = top; y < bottom; y++) {
		for (int32 x = 0; x < kWidth; x++) {
			for (int32 i = 0; i < 4; i++)
				sum += abs(image.pixels[y][x][i] - kBackground[i]);
		}
	}
	return sum;
}


int
main()
{
	BApplication app("application/x-vnd.Renku-CompositeSubpixelTest");

	BBitmap bitmap(BRect(0, 0, kWidth - 1, kHeight - 1), B_RGBA32, true);
	bool userSetting;
	if (bitmap.InitCheck() != B_OK
		|| bitmap.BitsLength() != (int32)sizeof(Image)
		|| get_subpixel_antialiasing(&userSetting) != B_OK
		|| !bitmap.Lock()) {
		printf("CANNOT RUN: no bitmap, or no setting\n");
		return 2;
	}
	BView* view = new BView(bitmap.Bounds(), "canvas", B_FOLLOW_NONE,
		B_WILL_DRAW);
	bitmap.AddChild(view);
	view->SetHighColor(kHigh);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetFontSize(16);

	int32 failed = 0;
	const int32 count = sizeof(kNames) / sizeof(kNames[0]);
	for (int32 i = 0; i < count; i++) {
		static Image grey;
		static Image subpixel;
		draw(bitmap, view, B_ALPHA_COMPOSITE_SOURCE_IN + i, false, grey);
		draw(bitmap, view, B_ALPHA_COMPOSITE_SOURCE_IN + i, true, subpixel);

		int32 wrong = 0;
		int32 greatest = 0;
		for (int32 y = 0; y < kTextTop; y++) {
			for (int32 x = 0; x < kWidth; x++) {
				int32 difference = 0;
				for (int32 j = 0; j < 4; j++) {
					difference = max_c(difference, abs(grey.pixels[y][x][j]
						- subpixel.pixels[y][x][j]));
				}
				if (difference > kShapeTolerance)
					wrong++;
				greatest = max_c(greatest, difference);
			}
		}

		const int32 greyText = change(grey, kTextTop, kHeight);
		const int32 percent = greyText == 0
			? 0 : 100LL * change(subpixel, kTextTop, kHeight) / greyText;
		const bool ok = wrong == 0 && change(grey, 0, kTextTop) != 0
			&& abs(percent - 100) <= kTextTolerance;
		printf("%-16s %s: %d pixels of the shapes differ, by up to %d; text "
			"%d %%\n", kNames[i], ok ? "ok" : "WRONG", (int)wrong,
			(int)greatest, (int)percent);
		if (!ok)
			failed++;
	}

	set_subpixel_antialiasing(userSetting);
	bitmap.Unlock();

	printf("%s: %d of %d functions wrong\n", failed == 0 ? "PASS" : "FAIL",
		(int)failed, (int)count);
	return failed == 0 ? 0 : 1;
}
