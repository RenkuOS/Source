/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Tests of the HEIC translator's reader and decoder, without the
 * Translation Kit: real files decode to the picture they were made from,
 * transformations included, the size the header gives is the decoded size,
 * and damaged files are refused.
 */


#include "HEICDecoder.h"
#include "HEIFReader.h"

#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "samples.h"


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		sTests++; \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


// The gradient the samples were made from, R, G and B at (x, y).
static void
gradient_pixel(int x, int y, int rgb[3])
{
	rgb[0] = x * 255 / 63;
	rgb[1] = y * 255 / 47;
	rgb[2] = (x + y) * 255 / 110;
}


// Decodes a sample and compares it with the gradient it was made from, as
// the transformation maps it, within the loss of the coding and the
// conversion to RGB. The size from the header must be the decoded size.
static void
test_decode(const char* name, const uint8* file, size_t size, uint32 width,
	uint32 height, bool rotated)
{
	printf("%s\n", name);
	HEICImage image;
	CHECK(decode_heic(file, size, image) == B_OK);
	CHECK(image.width == width && image.height == height);
	if (image.width != width || image.height != height)
		return;

	int worst = 0;
	int64 sum = 0;
	for (uint32 row = 0; row < height; row++) {
		for (uint32 column = 0; column < width; column++) {
			// the rotated sample is the 40x30 window at (15, 7), turned:
			// output (column, row) comes from window (39 - row, column)
			int rgb[3];
			if (rotated)
				gradient_pixel(15 + 39 - row, 7 + column, rgb);
			else
				gradient_pixel(column, row, rgb);
			// B_RGBA32 is B, G, R, A in memory
			const uint8* pixel = image.bits + ((size_t)row * width + column) * 4;
			const int got[4] = { pixel[2], pixel[1], pixel[0], pixel[3] };
			const int want[4] = { rgb[0], rgb[1], rgb[2], 255 };
			for (int c = 0; c < 4; c++) {
				int difference = abs(got[c] - want[c]);
				worst = std::max(worst, difference);
				sum += difference;
			}
		}
	}
	double mean = (double)sum / ((size_t)width * height * 4);
	printf("  difference from the source: largest %d, mean %.2f\n", worst,
		mean);
	CHECK(worst <= 16 && mean <= 2);

	uint32 headerWidth;
	uint32 headerHeight;
	CHECK(heic_size(file, size, &headerWidth, &headerHeight) == B_OK);
	CHECK(headerWidth == width && headerHeight == height);
}


// Every file cut short is refused, and nothing reads past its end (the copy
// is exactly as long as the cut).
static void
test_truncated(const uint8* file, size_t size)
{
	printf("truncated files\n");
	int decoded = 0;
	for (size_t length = 0; length < size; length++) {
		std::vector<uint8> copy(file, file + length);
		HEICImage image;
		if (decode_heic(copy.data(), copy.size(), image) == B_OK)
			decoded++;
	}
	printf("  %d of %zu decoded\n", decoded, size);
	CHECK(decoded == 0);
}


// The size from the header needs no decoding, so it is far faster than the
// picture.
static void
test_header_only(const uint8* file, size_t size)
{
	printf("header only\n");
	bigtime_t start = system_time();
	uint32 width;
	uint32 height;
	for (int i = 0; i < 100; i++)
		heic_size(file, size, &width, &height);
	bigtime_t sizeTime = system_time() - start;
	start = system_time();
	for (int i = 0; i < 100; i++) {
		HEICImage image;
		decode_heic(file, size, image);
	}
	bigtime_t decodeTime = system_time() - start;
	printf("  100 sizes in %lld us, 100 decodes in %lld us\n",
		(long long)sizeTime, (long long)decodeTime);
	CHECK(sizeTime * 10 < decodeTime);
}


int
main()
{
	test_decode("gradient", kGradient, sizeof(kGradient), 64, 48, false);
	test_decode("clean aperture and rotation", kRotated, sizeof(kRotated),
		30, 40, true);
	test_truncated(kGradient, sizeof(kGradient));
	test_header_only(kGradient, sizeof(kGradient));

	printf("%d checks, %d failed\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
