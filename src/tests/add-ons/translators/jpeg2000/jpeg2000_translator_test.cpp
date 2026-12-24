/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Writes and reads JPEG 2000 images with the installed translator in threads
// made with spawn_thread(), which have a stack of 256 kB, first in one and
// then in several at once. Without the fix, the threads crash.


#include <stdio.h>
#include <stdlib.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <DataIO.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kJP2Format = 'JP2 ';
static const int32 kWidth = 640;
static const int32 kHeight = 480;
static const int32 kMaxThreads = 6;

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Writes a gradient, reads it back, and compares the two.
static status_t
round_trip(void*)
{
	BBitmap* bitmap = new BBitmap(BRect(0, 0, kWidth - 1, kHeight - 1),
		B_BITMAP_NO_SERVER_LINK, B_RGB32);
	uint8* bits = (uint8*)bitmap->Bits();
	for (int32 y = 0; y < kHeight; y++) {
		for (int32 x = 0; x < kWidth; x++) {
			uint8* pixel = bits + (y * kWidth + x) * 4;
			pixel[0] = x * 255 / kWidth;
			pixel[1] = y * 255 / kHeight;
			pixel[2] = 128;
			pixel[3] = 255;
		}
	}

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BBitmapStream source(bitmap);
		// owns the bitmap
	BMallocIO file;
	status_t status = roster->Translate(&source, NULL, NULL, &file,
		kJP2Format);
	if (status != B_OK)
		return status;

	file.Seek(0, SEEK_SET);
	BMallocIO output;
	status = roster->Translate(&file, NULL, NULL, &output,
		B_TRANSLATOR_BITMAP);
	if (status != B_OK)
		return status;

	size_t size = kWidth * kHeight * 4;
	if (output.BufferLength() != sizeof(TranslatorBitmap) + size)
		return B_BAD_DATA;
	const uint8* pixels = (const uint8*)output.Buffer()
		+ sizeof(TranslatorBitmap);
	int64 difference = 0;
	for (size_t i = 0; i < size; i++) {
		if (i % 4 != 3)
			difference += abs(pixels[i] - bits[i]);
	}
	return difference <= (int64)size * 3 ? B_OK : B_BAD_DATA;
}


static bool
run(int32 count)
{
	thread_id threads[kMaxThreads];
	for (int32 i = 0; i < count; i++) {
		threads[i] = spawn_thread(&round_trip, "round trip",
			B_NORMAL_PRIORITY, NULL);
		resume_thread(threads[i]);
	}

	bool succeeded = true;
	for (int32 i = 0; i < count; i++) {
		status_t result;
		if (wait_for_thread(threads[i], &result) != B_OK || result != B_OK)
			succeeded = false;
	}
	return succeeded;
}


int
main()
{
	BApplication app("application/x-vnd.Renku-JPEG2000TranslatorTest");

	check(run(1), "write and read in a thread with a small stack");
	check(run(kMaxThreads), "write and read in several threads at once");

	return sFailures == 0 ? 0 : 1;
}
