/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Reads AVIF images with the installed translator: widths that are not a
// multiple of four, transparency, gray with 8 and 10 bits, and whether the
// memory is given back. Saves images as well, and compares them.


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


// Saves a picture and reads it again. Returns the largest difference of a color
// on average, and the size of the file.
static float
save_image(color_space colors, int32 pixelFormat, int32 quality, off_t* _size)
{
	BBitmap bitmap(BRect(0, 0, 300, 200), colors);
	const int32 pixelSize = colors == B_GRAY8 ? 1 : 4;
	for (int32 y = 0; y <= 200; y++) {
		uint8* row = (uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
		for (int32 x = 0; x <= 300; x++) {
			// soft colors with some texture
			uint8* pixel = row + x * pixelSize;
			pixel[0] = 40 + x / 2 + (x * y) % 7;
			if (pixelSize == 4) {
				pixel[1] = 60 + y / 2;
				pixel[2] = 200 - x / 3;
				pixel[3] = colors == B_RGBA32 ? 255 - y : 255;
			}
		}
	}

	BMessage settings;
	if (quality >= 0) {
		settings.AddInt32("output quality", quality);
		settings.AddInt32("pixfmt", pixelFormat);
	}
	BBitmapStream input(&bitmap);
	BMallocIO file;
	status_t status = BTranslatorRoster::Default()->Translate(&input, NULL,
		&settings, &file, 'AVIF');
	BBitmap* detached;
	input.DetachBitmap(&detached);
	*_size = file.BufferLength();
	if (status != B_OK)
		return 255;

	BBitmap* result = read_image((const uint8*)file.Buffer(),
		file.BufferLength());
	if (result == NULL || result->Bounds() != bitmap.Bounds()) {
		delete result;
		return 255;
	}
	int64 sums[4] = {};
	for (int32 y = 0; y <= 200; y++) {
		const uint8* from = (const uint8*)bitmap.Bits()
			+ y * bitmap.BytesPerRow();
		const uint8* to = (const uint8*)result->Bits()
			+ y * result->BytesPerRow();
		for (int32 x = 0; x <= 300; x++) {
			for (int32 i = 0; i < (colors == B_RGBA32 ? 4 : 3); i++) {
				sums[i] += abs(to[x * 4 + i]
					- from[pixelSize == 4 ? x * 4 + i : x]);
			}
		}
	}
	delete result;
	int64 worst = 0;
	for (int32 i = 0; i < 4; i++)
		worst = max_c(worst, sums[i]);
	return (float)worst / (301 * 201);
}


static void
check_saving(const char* name, color_space colors, int32 pixelFormat,
	int32 quality, float limit)
{
	off_t size = 0;
	float difference = save_image(colors, pixelFormat, quality, &size);
	printf("  differs by %.2f, %d bytes\n", difference, (int)size);
	check(difference < limit, name);
}


static void
test_saving()
{
	// The default settings first, as the others stay. These are only the
	// defaults if no settings of the translator were saved before.
	check_saving("save with the default settings", B_RGB32, 0, -1, 2);
	check_saving("save transparency", B_RGBA32, 1, 80, 2);
	check_saving("save gray", B_GRAY8, 1, 80, 2);
	check_saving("save 4:2:2", B_RGB32, 2, 80, 2.5);
	check_saving("save 4:2:0", B_RGB32, 3, 80, 2.5);
	check_saving("save the best quality", B_RGB32, 1, 100, 0.6);

	off_t small = 0;
	off_t large = 0;
	save_image(B_RGB32, 1, 30, &small);
	save_image(B_RGB32, 1, 90, &large);
	check(small > 0 && small < large, "less quality makes a smaller file");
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
	test_saving();

	return sFailures == 0 ? 0 : 1;
}
