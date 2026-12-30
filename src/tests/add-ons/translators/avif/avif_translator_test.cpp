/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Reads AVIF images with the installed translator: widths that are not a
// multiple of four, transparency, gray with 8 and 10 bits, and whether the
// memory is given back.


#include <stdio.h>
#include <stdlib.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <DataIO.h>
#include <OS.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>

#include "samples.h"


static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Reads the image into a BBitmap, as a program does. The caller owns it.
static BBitmap*
read_image(const uint8* data, size_t size)
{
	BMemoryIO file(data, size);
	BBitmapStream output;
	BBitmap* bitmap = NULL;
	if (BTranslatorRoster::Default()->Translate(&file, NULL, NULL, &output,
			B_TRANSLATOR_BITMAP) != B_OK
		|| output.DetachBitmap(&bitmap) != B_OK) {
		return NULL;
	}
	return bitmap;
}


static bool
is_color(const BBitmap* bitmap, int32 x, int32 y, int32 red, int32 green,
	int32 blue, int32 alpha)
{
	const uint8* pixel = (const uint8*)bitmap->Bits()
		+ y * bitmap->BytesPerRow() + x * 4;
	if (abs(pixel[2] - red) <= 5 && abs(pixel[1] - green) <= 5
		&& abs(pixel[0] - blue) <= 5 && abs(pixel[3] - alpha) <= 5) {
		return true;
	}
	printf("  (%d, %d, %d, %d) at %d, %d\n", pixel[2], pixel[1], pixel[0],
		pixel[3], (int)x, (int)y);
	return false;
}


static void
test_image(const char* name, const uint8* data, size_t size,
	color_space colors, const uint8 left[4], const uint8 right[4])
{
	BBitmap* bitmap = read_image(data, size);
	bool matches = bitmap != NULL && bitmap->ColorSpace() == colors
		&& bitmap->Bounds() == BRect(0, 0, 12, 9);
	for (int32 y = 0; matches && y < 10; y += 9) {
		matches = is_color(bitmap, 0, y, left[0], left[1], left[2], left[3])
			&& is_color(bitmap, 12, y, right[0], right[1], right[2], right[3]);
	}
	check(matches, name);
	delete bitmap;
}


static size_t
team_memory()
{
	size_t memory = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		memory += info.ram_size;
	return memory;
}


static void
test_memory()
{
	delete read_image(kLarge, sizeof(kLarge));
	size_t before = team_memory();
	for (int32 i = 0; i < 20; i++) {
		BBitmap* bitmap = read_image(kLarge, sizeof(kLarge));
		if (bitmap == NULL) {
			check(false, "an image of 1001 x 750 is read");
			return;
		}
		delete bitmap;
	}
	size_t after = team_memory();
	int32 growth = after > before ? (int32)((after - before) / 1024) : 0;

	// each image takes 4 MB while it is read
	printf("  %d KB more after 20 images\n", (int)growth);
	check(growth < 16 * 1024, "the memory is given back");
}


int
main()
{
	BApplication app("application/x-vnd.Renku-AVIFTranslatorTest");

	static const uint8 kOrange[4] = { 200, 100, 40, 255 };
	static const uint8 kBlue[4] = { 40, 100, 200, 255 };
	static const uint8 kClearBlue[4] = { 40, 100, 200, 64 };
	static const uint8 kDark[4] = { 60, 60, 60, 255 };
	static const uint8 kLight[4] = { 200, 200, 200, 255 };

	test_image("color", kColor, sizeof(kColor), B_RGB32, kOrange, kBlue);
	test_image("transparency", kAlpha, sizeof(kAlpha), B_RGBA32, kOrange,
		kClearBlue);
	test_image("gray, 8 bits", kGray8, sizeof(kGray8), B_RGB32, kDark, kLight);
	test_image("gray, 10 bits", kGray10, sizeof(kGray10), B_RGB32, kDark,
		kLight);
	test_memory();

	return sFailures == 0 ? 0 : 1;
}
