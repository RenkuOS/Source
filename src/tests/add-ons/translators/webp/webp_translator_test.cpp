/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Writes WebP images with the installed translator and reads them back: a
// file shorter than 256 bytes is recognized, and the pixels are written at
// once.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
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


int
main()
{
	BApplication app("application/x-vnd.Renku-WebPTranslatorTest");

	test_size(8, 8, true);
	test_size(301, 200, false);

	return sFailures == 0 ? 0 : 1;
}
