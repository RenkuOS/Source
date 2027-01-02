/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


/*!	\file wide_spans_test.cpp
	\brief Tests that AGG's scanlines and lines may be wider than 32767.

	Does not use app_server. Exit code: 0 passed, 1 failed.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <agg_rasterizer_scanline_aa.h>
#include <agg_scanline_p.h>
#include <agg_scanline_u.h>

#include "agg_scanline_p_subpix.h"
#include "agg_scanline_u_subpix.h"


static bool sFailed;


static void
add_cell(agg::scanline_p8& line, int x)
{
	line.add_cell(x, 100);
}


static void
add_cell(agg::scanline_u8& line, int x)
{
	line.add_cell(x, 100);
}


static void
add_cell(agg::scanline_p8_subpix& line, int x)
{
	line.add_cell(x, 100, 100, 100);
}


static void
add_cell(agg::scanline_u8_subpix& line, int x)
{
	line.add_cell(x, 100, 100, 100);
}


/*!	Adds one run of \a width pixels at \a left, as cells or as a span, and
	compares what the scanline says about it.
*/
template<class Scanline>
static void
check(Scanline& line, const char* name, int coversPerPixel, int left,
	int width, bool cells)
{
	line.reset(left, left + width);
	if (cells) {
		for (int x = left; x < left + width; x++)
			add_cell(line, x);
	} else
		line.add_span(left, width, 255);

	typename Scanline::const_iterator span = line.begin();
	int length = span->len;
	if (length < 0 && !cells)
		length = -length;
			// a solid span of the packed scanlines
	if (line.num_spans() != 1 || span->x != left
		|| length != width * coversPerPixel) {
		printf("%s, %s: %d pixels at %d became length %d at %d\n", name,
			cells ? "cells" : "span", width, left, (int)span->len,
			(int)span->x);
		sFailed = true;
	}
}


//!	Compares each cover of a triangle, \a width by 4 pixels, with its area.
static void
check_slope(int width)
{
	agg::rasterizer_scanline_aa<> rasterizer;
	rasterizer.move_to_d(0, 0);
	rasterizer.line_to_d(width, 4);
	rasterizer.line_to_d(0, 4);

	agg::scanline_p8 line;
	int wrong = 0, pixels = 0;
	if (rasterizer.rewind_scanlines())
		line.reset(rasterizer.min_x(), rasterizer.max_x());
	while (rasterizer.sweep_scanline(line)) {
		agg::scanline_p8::const_iterator span = line.begin();
		for (unsigned i = line.num_spans(); i > 0; i--, ++span) {
			const int length = abs(span->len);
			for (int j = 0; j < length; j++, pixels++) {
				const double edge = (span->x + j + 0.5) * 4 / width;
				const double area = line.y() + 1 - edge < 1
					? line.y() + 1 - edge : 1;
				const int cover = span->covers[span->len < 0 ? 0 : j];
				if (fabs(cover - area * 255) > 3)
					wrong++;
			}
		}
	}

	// The four rows fill a quarter, half, three quarters and all of the width.
	if (wrong > 0 || abs(pixels - width / 4 * 10) > width / 10) {
		printf("slope of %d pixels: %d of %d covers are wrong\n", width,
			wrong, pixels);
		sFailed = true;
	}
}


int
main()
{
	const int kWidths[] = { 1, 10922, 10923, 21846, 32767, 32768, 65636,
		200000 };
	const int kLefts[] = { 0, 32767, 32768, 100000 };

	agg::scanline_p8 packed;
	agg::scanline_u8 unpacked;
	agg::scanline_p8_subpix packedSubpixel;
	agg::scanline_u8_subpix unpackedSubpixel;
	for (int i = 0; i < 8 * 4 * 2; i++) {
		const int width = kWidths[i / 8];
		const int left = kLefts[i / 2 % 4];
		const bool cells = i % 2 != 0;
		check(packed, "p8", 1, left, width, cells);
		check(unpacked, "u8", 1, left, width, cells);
		check(packedSubpixel, "p8_subpix", 3, left, width, cells);
		check(unpackedSubpixel, "u8_subpix", 3, left, width, cells);
	}

	const int kSlopes[] = { 1000, 16383, 16384, 17000, 40000, 5000000 };
	for (int i = 0; i < 6 && !sFailed; i++)
		check_slope(kSlopes[i]);
			// the fault leads to an endless recursion with the last one

	printf(sFailed ? "FAIL\n" : "PASS\n");
	return sFailed ? 1 : 0;
}
