/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks app_server's blend_line32() (drawing_support.h), which blends
	B_ALPHA_OVERLAY solid fills, against the per-pixel formula of the old
	implementation, for every alpha, every start offset within 64 bytes and
	every length up to 80 pixels: the color channels must equal the old code's
	result, the alpha byte must be 255, and the pixels around the row must not
	change. The old code blended into a stack buffer whose alpha bytes it never
	set, and copied them over the destination.
*/


#include <stdio.h>
#include <string.h>

#include "drawing_support.h"


static const int32 kMaxLength = 80;
static const int32 kGuard = 16;
	// pixels before and after the row
static const int32 kOffsets = 16;
	// start offsets in pixels from a 64-byte boundary


static uint32 sSeed = 12345;


static uint32
random_value()
{
	// xorshift32
	sSeed ^= sSeed << 13;
	sSeed ^= sSeed >> 17;
	sSeed ^= sSeed << 5;
	return sSeed;
}


/*!	The color channels as the old blend_line32() computed them, per pixel.
	The alpha byte is the value the old code wrote: undefined, so it is not
	part of the reference.
*/
static void
reference_blend(uint8* pixel, uint8 r, uint8 g, uint8 b, uint8 a)
{
	uint8 pr = (r * a) >> 8;
	uint8 pg = (g * a) >> 8;
	uint8 pb = (b * a) >> 8;
	uint8 ia = 255 - a;
	pixel[0] = ((pixel[0] * ia) >> 8) + pb;
	pixel[1] = ((pixel[1] * ia) >> 8) + pg;
	pixel[2] = ((pixel[2] * ia) >> 8) + pr;
	pixel[3] = 255;
}


int
main()
{
	static const int32 kPixels = kGuard + kOffsets + kMaxLength + kGuard;
	alignas(64) static uint8 original[kPixels * 4];
	alignas(64) static uint8 actual[kPixels * 4];
	alignas(64) static uint8 expected[kPixels * 4];

	static const uint8 kColors[][3] = {
		{ 0, 0, 0 }, { 255, 255, 255 }, { 7, 80, 160 }, { 0, 0, 0 },
		{ 0, 0, 0 }
	};
	const int32 colorCount = sizeof(kColors) / sizeof(kColors[0]);

	int64 cases = 0;
	int64 failures = 0;
	for (int32 alpha = 0; alpha < 256; alpha++) {
		for (int32 color = 0; color < colorCount; color++) {
			uint8 r = kColors[color][0];
			uint8 g = kColors[color][1];
			uint8 b = kColors[color][2];
			if (color >= 3) {
				// random colors
				r = (uint8)random_value();
				g = (uint8)random_value();
				b = (uint8)random_value();
			}
			for (int32 offset = 0; offset < kOffsets; offset++) {
				for (int32 length = 0; length <= kMaxLength; length++) {
					// random destination, also its alpha bytes
					for (int32 i = 0; i < kPixels * 4; i++)
						original[i] = (uint8)random_value();
					memcpy(actual, original, sizeof(actual));
					memcpy(expected, original, sizeof(expected));

					int32 start = kGuard + offset;
					for (int32 i = 0; i < length; i++)
						reference_blend(expected + (start + i) * 4, r, g, b,
							alpha);
					blend_line32(actual + start * 4, length, r, g, b, alpha);

					cases++;
					if (memcmp(actual, expected, sizeof(actual)) == 0)
						continue;

					failures++;
					if (failures > 10)
						continue;
					for (int32 i = 0; i < kPixels * 4; i++) {
						if (actual[i] == expected[i])
							continue;
						printf("FAIL alpha %" B_PRId32 " color %u %u %u offset %"
							B_PRId32 " length %" B_PRId32 ": pixel %" B_PRId32
							" byte %" B_PRId32 " is %u, expected %u\n", alpha, r,
							g, b, offset, length, i / 4 - start, i % 4,
							actual[i], expected[i]);
						break;
					}
				}
			}
		}
	}

	printf("%s: %" B_PRId64 " of %" B_PRId64 " cases differ\n",
		failures == 0 ? "PASS" : "FAIL", failures, cases);
	return failures == 0 ? 0 : 1;
}
