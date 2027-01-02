/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Saves icons with the installed translator, checks the values in the file that
// other programs rely on, and reads the icon back. With a folder as argument,
// the icons are also saved there, for a look with other programs.


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <File.h>
#include <String.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kICOFormat = 'ICO ';
static const size_t kHeadersSize = 6 + 16;
	// of the file, and the directory entry of its only icon

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static uint32
get_uint32(const uint8* data)
{
	return data[0] | data[1] << 8 | data[2] << 16 | (uint32)data[3] << 24;
}


static void
test_icon(int32 width, int32 height, int32 bitsPerPixel, const char* folder)
{
	printf("%" B_PRId32 " x %" B_PRId32 ", %" B_PRId32 " bits\n", width, height,
		bitsPerPixel);

	size_t size = width * height * 4;
	uint8 bits[48 * 48 * 4];
	for (int32 y = 0; y < height; y++) {
		for (int32 x = 0; x < width; x++) {
			uint8* pixel = bits + 4 * (y * width + x);
			pixel[0] = 5 * x;
			pixel[1] = 5 * y;
			pixel[2] = 200;
			if (bitsPerPixel == 32)
				pixel[3] = x < 4 ? 0 : 3 * (x + y);
			else
				pixel[3] = x < 4 ? 0 : 255;
			if (bitsPerPixel == 8) {
				pixel[0] = 10 * (x / 4);
				pixel[1] = 10 * (y / 4);
			}
		}
	}

	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds.Set(0, 0, width - 1, height - 1);
	header.rowBytes = width * 4;
	header.colors = bitsPerPixel == 24 ? B_RGB32 : B_RGBA32;
	header.dataSize = size;
	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_HOST_TO_BENDIAN);

	BMallocIO source;
	source.Write(&header, sizeof(header));
	source.Write(bits, size);
	source.Seek(0, SEEK_SET);

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BMallocIO file;
	status_t status = roster->Translate(&source, NULL, NULL, &file, kICOFormat);
	check(status == B_OK, "write");
	if (status != B_OK || file.BufferLength() < kHeadersSize + 40)
		return;

	if (folder != NULL) {
		BString path;
		path.SetToFormat("%s/%" B_PRId32 "x%" B_PRId32 "-%" B_PRId32 ".ico",
			folder, width, height, bitsPerPixel);
		BFile copy(path, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		copy.Write(file.Buffer(), file.BufferLength());
	}

	const uint8* data = (const uint8*)file.Buffer();
	const uint8* bitmapHeader = data + kHeadersSize;
	check(bitmapHeader[14] == bitsPerPixel, "bits per pixel");
	check(get_uint32(data + 14) == file.BufferLength() - kHeadersSize,
		"the size of the icon is the one in the directory");
	check(get_uint32(bitmapHeader + 8) == 2 * (uint32)height,
		"the height includes the mask");

	// the mask is at the end, from the last row to the first
	size_t maskRowBytes = (width + 31) / 32 * 4;
	size_t rowBytes = (width * bitsPerPixel + 31) / 32 * 4;
	size_t colors = bitsPerPixel == 8 ? 256 * 4 : 0;
	size_t expected = kHeadersSize + 40 + colors
		+ height * (rowBytes + maskRowBytes);
	check(file.BufferLength() == expected, "the image and the mask are there");
	if (file.BufferLength() == expected) {
		bool same = true;
		bool clean = true;
		for (int32 y = 0; y < height; y++) {
			const uint8* row = data + expected - (y + 1) * maskRowBytes;
			for (int32 x = 0; x < width; x++) {
				bool masked = (row[x / 8] & (0x80 >> (x % 8))) != 0;
				if (masked != (bits[4 * (y * width + x) + 3] == 0))
					same = false;
			}
			for (size_t x = width / 8; x < maskRowBytes; x++) {
				if (row[x] != 0)
					clean = false;
			}
		}
		check(same, "the mask hides the transparent pixels");
		check(clean, "the rest of the mask is empty");
	}

	file.Seek(0, SEEK_SET);
	BMallocIO output;
	status = roster->Translate(&file, NULL, NULL, &output, B_TRANSLATOR_BITMAP);
	check(status == B_OK
		&& output.BufferLength() == sizeof(TranslatorBitmap) + size, "read");
	if (status != B_OK
		|| output.BufferLength() != sizeof(TranslatorBitmap) + size)
		return;

	const uint8* pixels = (const uint8*)output.Buffer()
		+ sizeof(TranslatorBitmap);
	bool same = true;
	for (size_t i = 0; i < size; i += 4) {
		if (bits[i + 3] == 0) {
			// the color of a transparent pixel doesn't matter
			if (memcmp(pixels + i, &B_TRANSPARENT_MAGIC_RGBA32, 4) != 0)
				same = false;
		} else if (memcmp(pixels + i, bits + i, 4) != 0)
			same = false;
	}
	check(same, "the icon is the same");
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.Renku-ICOTranslatorTest");
	const char* folder = argc > 1 ? argv[1] : NULL;

	test_icon(32, 32, 32, folder);
	test_icon(48, 48, 32, folder);
	test_icon(48, 16, 32, folder);
	test_icon(16, 48, 32, folder);
	test_icon(48, 48, 24, folder);
	test_icon(48, 16, 24, folder);
	test_icon(32, 32, 8, folder);
	test_icon(16, 32, 8, folder);

	return sFailures == 0 ? 0 : 1;
}
