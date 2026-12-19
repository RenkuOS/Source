/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "ColorConvert.h"

#include <string.h>


static inline uint8_t
clamp_u8(int32_t v)
{
	if (v < 0)
		return 0;
	if (v > 255)
		return 255;
	return (uint8_t)v;
}


void
fthd_yuyv_to_rgb32(uint8_t* dst, const uint8_t* src, size_t srcLength,
	uint32_t width, uint32_t height)
{
	if (dst == NULL || src == NULL || width == 0 || height == 0)
		return;

	size_t totalPixels = (size_t)width * height;
	size_t maxPairs = totalPixels / 2;
	size_t availPairs = srcLength / 4;
	size_t pairs = availPairs < maxPairs ? availPairs : maxPairs;

	for (size_t i = 0; i < pairs; i++, src += 4) {
		int32_t u = (int32_t)src[1] - 128;
		int32_t v = (int32_t)src[3] - 128;
		int32_t rPart = 409 * v + 128;
		int32_t gPart = -100 * u - 208 * v + 128;
		int32_t bPart = 516 * u + 128;

		int32_t y0 = 298 * ((int32_t)src[0] - 16);
		*dst++ = clamp_u8((y0 + bPart) >> 8);
		*dst++ = clamp_u8((y0 + gPart) >> 8);
		*dst++ = clamp_u8((y0 + rPart) >> 8);
		*dst++ = 255;

		int32_t y1 = 298 * ((int32_t)src[2] - 16);
		*dst++ = clamp_u8((y1 + bPart) >> 8);
		*dst++ = clamp_u8((y1 + gPart) >> 8);
		*dst++ = clamp_u8((y1 + rPart) >> 8);
		*dst++ = 255;
	}

	if (pairs < maxPairs) {
		size_t remainingBytes = (totalPixels - pairs * 2) * 4;
		memset(dst, 0, remainingBytes);
	}
}
