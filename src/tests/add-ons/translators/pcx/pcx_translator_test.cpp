/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Reads a PCX image with 16 colors with the installed translator. The palette
// of such an image is in its header.


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


int
main()
{
	BApplication app("application/x-vnd.Renku-PCXTranslatorTest");

	// 16 pixels, one of each color, with 4 bits per pixel in one plane
	uint8 header[128];
	memset(header, 0, sizeof(header));
	header[0] = 10;
		// manufacturer
	header[1] = 5;
		// version
	header[2] = 1;
		// encoding
	header[3] = 4;
		// bits per pixel
	header[8] = 15;
		// xMax, yMax stays 0
	uint8* palette = header + 16;
	for (int32 i = 0; i < 48; i++)
		palette[i] = 5 * i + 3;
	header[65] = 1;
		// planes
	header[66] = 8;
		// bytes per line
	header[68] = 1;
		// color palette
	header[71] = 2;
		// 512 pixels screen width
	memset(header + 74, 0xee, 54);
		// unused

	BMallocIO file;
	file.Write(header, sizeof(header));
	for (int32 i = 0; i < 16; i += 2) {
		uint8 pixels = i << 4 | (i + 1);
		if (pixels >= 0xc0) {
			// must be written as a run
			uint8 run = 0xc1;
			file.Write(&run, 1);
		}
		file.Write(&pixels, 1);
	}
	file.Seek(0, SEEK_SET);

	BMallocIO output;
	status_t status = BTranslatorRoster::Default()->Translate(&file, NULL,
		NULL, &output, B_TRANSLATOR_BITMAP);
	check(status == B_OK, "read");
	if (status != B_OK)
		return 1;

	check(output.BufferLength() == sizeof(TranslatorBitmap) + 16 * 4,
		"all pixels are there");
	if (output.BufferLength() != sizeof(TranslatorBitmap) + 16 * 4)
		return 1;

	const uint8* pixels = (const uint8*)output.Buffer()
		+ sizeof(TranslatorBitmap);
	bool same = true;
	for (int32 i = 0; i < 16; i++) {
		const uint8* pixel = pixels + 4 * i;
		const uint8* color = palette + 3 * i;
		if (pixel[2] != color[0] || pixel[1] != color[1]
			|| pixel[0] != color[2]) {
			printf("  color %" B_PRId32 ": expected %d, %d, %d, got %d, %d, %d"
				"\n", i, color[0], color[1], color[2], pixel[2], pixel[1],
				pixel[0]);
			same = false;
		}
	}
	check(same, "the colors are the ones of the palette");

	return sFailures == 0 ? 0 : 1;
}
