/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#ifdef HOST_UNIT_TEST
#include <stdint.h>
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint8_t uint8;
typedef int64_t bigtime_t;

struct BRect {
	float left;
	float top;
	float right;
	float bottom;

	BRect() : left(0), top(0), right(-1), bottom(-1) {}
	BRect(float l, float t, float r, float b)
		: left(l), top(t), right(r), bottom(b) {}
};
#endif

#include "WindowTransformSolver.h"

#define CHECK(e) do { \
	if (!(e)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #e); \
		return 1; \
	} \
} while (0)


static uint32
pack_bgra(uint8 b, uint8 g, uint8 r, uint8 a)
{
	return (uint32)b | ((uint32)g << 8) | ((uint32)r << 16)
		| ((uint32)a << 24);
}


static float
bits_to_float(uint32 bits)
{
	float v = 0.0f;
	memcpy(&v, &bits, sizeof(v));
	return v;
}


int
main()
{
	using namespace BPrivate;

	CHECK(ValidateWindowTransformTarget(BRect(10, 20, 409, 319)));
	CHECK(ValidateWindowTransformTarget(BRect(-100, 0, 100, 100)));
	CHECK(!ValidateWindowTransformTarget(BRect(10, 10, 11, 11)));
	CHECK(!ValidateWindowTransformTarget(BRect(100, 100, 50, 50)));
	CHECK(!ValidateWindowTransformTarget(BRect(0, 0, 40000, 100)));
	float nanVal = bits_to_float(0x7FC00000u);
	float posInf = bits_to_float(0x7F800000u);
	float negInf = bits_to_float(0xFF800000u);
	CHECK(!ValidateWindowTransformTarget(BRect(nanVal, 0, 100, 100)));
	CHECK(!ValidateWindowTransformTarget(BRect(0, 0, posInf, 100)));
	CHECK(!ValidateWindowTransformTarget(BRect(negInf, 0, 100, 100)));

	CHECK(EaseOutCubicProgress(100, 100, 0) == 1.0f);
	CHECK(EaseOutCubicProgress(50, 100, 200000) == 0.0f);
	CHECK(EaseOutCubicProgress(100, 100, 200000) == 0.0f);
	float mid = EaseOutCubicProgress(200000, 100000, 200000);
	CHECK(fabsf(mid - 0.875f) < 0.001f);
	CHECK(EaseOutCubicProgress(400000, 100000, 200000) == 1.0f);
	BRect r = InterpolateTransformRect(BRect(0, 0, 99, 99),
		BRect(100, 200, 299, 399), 0.5f);
	CHECK(fabsf(r.left - 50.0f) < 0.01f && fabsf(r.top - 100.0f) < 0.01f
		&& fabsf(r.right - 199.0f) < 0.01f
		&& fabsf(r.bottom - 249.0f) < 0.01f);
	CHECK(InterpolateTransformAlpha(255, 55, 0.5f) == 155);

	uint32 bg = pack_bgra(200, 200, 200, 255);
	uint32 src4[4] = { pack_bgra(10, 20, 30, 0), pack_bgra(40, 50, 60, 128),
		pack_bgra(70, 80, 90, 200), pack_bgra(100, 110, 120, 255) };
	uint32 dst4[4] = { 0, 0, 0, 0 };
	ScaleWindowRowBgra32(dst4, 10, 13, 10, 4, src4, src4, 4, 0, 255, false);
	for (int i = 0; i < 4; i++)
		CHECK(dst4[i] == (src4[i] | 0xFF000000u));
	uint32 dstA[4] = { bg, bg, bg, bg };
	ScaleWindowRowBgra32(dstA, 10, 13, 10, 4, src4, src4, 4, 0, 255, true);
	CHECK(dstA[0] == bg && (dstA[1] & 0xFF) >= 118 && (dstA[1] & 0xFF) <= 122
		&& dstA[3] == pack_bgra(100, 110, 120, 255));
	dstA[3] = bg;
	ScaleWindowRowBgra32(&dstA[3], 13, 13, 10, 4, src4, src4, 4, 0, 128, true);
	CHECK((dstA[3] & 0xFF) >= 148 && (dstA[3] & 0xFF) <= 152);

	uint32 row0[4] = { pack_bgra(0, 0, 0, 255), pack_bgra(200, 100, 50, 255),
		pack_bgra(40, 80, 120, 255), pack_bgra(40, 80, 120, 255) };
	uint32 row1[4] = { row0[0], row0[1], pack_bgra(160, 80, 120, 255),
		pack_bgra(160, 80, 120, 255) };
	uint32 dst2[2] = { 0, 0 };
	ScaleWindowRowBgra32(dst2, 0, 1, 0, 2, row0, row1, 4, 128, 255, false);
	CHECK((dst2[0] & 0xFF) >= 98 && (dst2[0] & 0xFF) <= 102
		&& ((dst2[0] >> 8) & 0xFF) >= 49 && ((dst2[0] >> 8) & 0xFF) <= 51
		&& ((dst2[0] >> 16) & 0xFF) >= 24 && ((dst2[0] >> 16) & 0xFF) <= 26
		&& (dst2[1] & 0xFF) >= 98 && (dst2[1] & 0xFF) <= 102);

	uint32 guarded[6] = { bg, bg, bg, bg, bg, bg };
	uint32 blk = pack_bgra(0, 0, 0, 255);
	uint32 wht = pack_bgra(255, 255, 255, 255);
	uint32 bw[4] = { blk, blk, wht, wht };
	ScaleWindowRowBgra32(&guarded[1], 1, 2, 0, 4, bw, bw, 4, 0, 0, false);
	CHECK(guarded[1] == bg);
	ScaleWindowRowBgra32(&guarded[1], 1, 2, 0, 4, bw, bw, 4, 0, 128, false,
		0, 1);
	CHECK(guarded[0] == bg && guarded[3] == bg && (guarded[1] & 0xFF) >= 98
		&& (guarded[1] & 0xFF) <= 102 && (guarded[2] & 0xFF) >= 98
		&& (guarded[2] & 0xFF) <= 102);
	uint32 s1[1] = { pack_bgra(12, 34, 56, 255) };
	uint32 d1[2] = { 0, 0 };
	ScaleWindowRowBgra32(d1, -5, -4, 0, 10, s1, s1, 1, 999, 255, false);
	CHECK(d1[0] == s1[0] && d1[1] == s1[0]);

	int32 y0 = -1;
	int32 y1 = -1;
	uint32 fy = 999;
	ComputeScaledSourceRow(-10, 0, 100, 200, y0, y1, fy);
	CHECK(y0 == 0 && y1 == 1 && fy == 0);
	ComputeScaledSourceRow(99, 0, 100, 200, y0, y1, fy);
	CHECK(y0 >= 0 && y0 < 200 && y1 >= 0 && y1 < 200);

	printf("OK: all WindowTransformSolver tests passed\n");
	return 0;
}
