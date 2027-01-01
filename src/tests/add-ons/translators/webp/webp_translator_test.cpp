/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Writes WebP images with the installed translator and reads them back: a
// file shorter than 256 bytes is recognized, and the pixels are written at
// once. The colors must be right for every color space that can be saved.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kWebPFormat = 'WebP';

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Counts the calls of Write().
class CountingIO : public BMallocIO {
public:
	CountingIO() : fWrites(0) {}

	virtual ssize_t Write(const void* buffer, size_t size)
	{
		fWrites++;
		return BMallocIO::Write(buffer, size);
	}

	int32 fWrites;
};


static void
test_size(int32 width, int32 height, bool isSmall)
{
	printf("%" B_PRId32 " x %" B_PRId32 "\n", width, height);

	BBitmap* bitmap = new BBitmap(BRect(0, 0, width - 1, height - 1),
		B_BITMAP_NO_SERVER_LINK, B_RGBA32);
	uint8* bits = (uint8*)bitmap->Bits();
	for (int32 i = 0; i < bitmap->BitsLength(); i += 4) {
		bits[i] = 40;
		bits[i + 1] = 120;
		bits[i + 2] = 200;
		bits[i + 3] = 255;
	}

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BBitmapStream source(bitmap);
		// owns the bitmap
	BMallocIO file;
	status_t status = roster->Translate(&source, NULL, NULL, &file,
		kWebPFormat);
	check(status == B_OK, "write");
	if (status != B_OK)
		return;
	if (isSmall)
		check(file.BufferLength() < 256, "the file is shorter than 256 bytes");

	file.Seek(0, SEEK_SET);
	translator_info info;
	status = roster->Identify(&file, NULL, &info);
	check(status == B_OK && info.type == kWebPFormat, "identify");

	file.Seek(0, SEEK_SET);
	CountingIO output;
	status = roster->Translate(&file, NULL, NULL, &output,
		B_TRANSLATOR_BITMAP);
	check(status == B_OK, "read");
	if (status != B_OK)
		return;

	size_t size = width * height * 4;
	check(output.BufferLength() == sizeof(TranslatorBitmap) + size,
		"all pixels are there");
	check(output.fWrites <= 2, "the header and the pixels are two writes");
	if (output.BufferLength() != sizeof(TranslatorBitmap) + size)
		return;

	const uint8* pixels = (const uint8*)output.Buffer()
		+ sizeof(TranslatorBitmap);
	int32 worst = 0;
	for (size_t i = 0; i < size; i++)
		worst = max_c(worst, abs(pixels[i] - bits[i]));
	check(worst <= 8, "the colors are the same");
}


static void
test_color_space(const char* name, color_space space, int32 bytesPerPixel,
	const uint8* color, bool supported)
{
	printf("%s\n", name);

	// rows have padding with 3 bytes per pixel
	const int32 kWidth = 33;
	const int32 kHeight = 20;
	int32 rowBytes = (kWidth * bytesPerPixel + 3) / 4 * 4;

	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds.Set(0, 0, kWidth - 1, kHeight - 1);
	header.rowBytes = rowBytes;
	header.colors = space;
	header.dataSize = rowBytes * kHeight;
	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_HOST_TO_BENDIAN);

	BMallocIO source;
	source.Write(&header, sizeof(header));
	for (int32 y = 0; y < kHeight; y++) {
		uint8 row[kWidth * 4];
		memset(row, 0, sizeof(row));
		for (int32 x = 0; x < kWidth; x++)
			memcpy(row + x * bytesPerPixel, color, bytesPerPixel);
		source.Write(row, rowBytes);
	}
	source.Seek(0, SEEK_SET);

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BMallocIO file;
	status_t status = roster->Translate(&source, NULL, NULL, &file,
		kWebPFormat);
	if (!supported) {
		check(status != B_OK, "refused");
		return;
	}
	check(status == B_OK, "write");
	if (status != B_OK)
		return;

	file.Seek(0, SEEK_SET);
	BMallocIO output;
	status = roster->Translate(&file, NULL, NULL, &output,
		B_TRANSLATOR_BITMAP);
	size_t size = kWidth * kHeight * 4;
	check(status == B_OK
		&& output.BufferLength() == sizeof(TranslatorBitmap) + size, "read");
	if (status != B_OK
		|| output.BufferLength() != sizeof(TranslatorBitmap) + size)
		return;

	const uint8 kExpected[4] = {40, 120, 200, 255};
	const uint8* pixels = (const uint8*)output.Buffer()
		+ sizeof(TranslatorBitmap);
	int32 worst = 0;
	for (size_t i = 0; i < size; i++)
		worst = max_c(worst, abs(pixels[i] - kExpected[i % 4]));
	check(worst <= 8, "the colors are right, and nothing is transparent");
}


int
main()
{
	BApplication app("application/x-vnd.Renku-WebPTranslatorTest");

	test_size(8, 8, true);
	test_size(301, 200, false);

	// always the same color
	const uint8 kBGRA[4] = {40, 120, 200, 255};
	const uint8 kBGRX[4] = {40, 120, 200, 0};
	const uint8 kRGB[3] = {200, 120, 40};
	const uint8 kXRGB[4] = {255, 200, 120, 40};
	test_color_space("B_RGBA32", B_RGBA32, 4, kBGRA, true);
	test_color_space("B_RGB32", B_RGB32, 4, kBGRX, true);
	test_color_space("B_RGB24", B_RGB24, 3, kBGRA, true);
	test_color_space("B_RGB24_BIG", B_RGB24_BIG, 3, kRGB, true);
	test_color_space("B_RGB32_BIG", B_RGB32_BIG, 4, kXRGB, false);
	test_color_space("B_RGBA32_BIG", B_RGBA32_BIG, 4, kXRGB, false);
	test_color_space("B_CMY24", B_CMY24, 3, kRGB, false);
	test_color_space("B_CMY32", B_CMY32, 4, kBGRX, false);
	test_color_space("B_CMYA32", B_CMYA32, 4, kBGRA, false);
	test_color_space("B_CMYK32", B_CMYK32, 4, kBGRX, false);

	return sFailures == 0 ? 0 : 1;
}
