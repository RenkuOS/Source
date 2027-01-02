/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Compares the rasterizer for LCD smoothing with the ordinary one: the cover
	of each third of a pixel has to be that of a pixel of the same shape, drawn
	three times as wide.
*/


#include <stdio.h>
#include <string.h>

#include <agg_path_storage.h>
#include <agg_rasterizer_scanline_aa.h>

#include "agg_rasterizer_scanline_aa_subpix.h"


static const int kWidth = 64;
static const int kHeight = 16;
static const int kRandomShapes = 100000;


//! A scanline for both rasterizers that stores the cover of thirds of pixels.
class Covers {
public:
	Covers()
		:
		fEmptySpans(0)
	{
		memset(fCovers, 0, sizeof(fCovers));
	}

	void reset(int, int) {}

	void reset_spans()
	{
		memset(fLine, 0, sizeof(fLine));
		fSpans = 0;
	}

	unsigned num_spans() const { return fSpans; }

	void finalize(int y)
	{
		memcpy(fCovers[y], fLine, sizeof(fLine));
	}

	// for the ordinary rasterizer
	void add_cell(int x, unsigned cover)
	{
		fLine[x] = cover;
		fSpans++;
	}

	// for the one for LCD smoothing
	void add_cell(int x, unsigned cover1, unsigned cover2, unsigned cover3)
	{
		fLine[x * 3] = cover1;
		fLine[x * 3 + 1] = cover2;
		fLine[x * 3 + 2] = cover3;
		fSpans++;
	}

	void add_span(int x, unsigned length, unsigned cover)
	{
		if (cover == 0)
			fEmptySpans++;
		memset(fLine + x * fUnit, cover, length * fUnit);
		fSpans++;
	}

	template<class Rasterizer>
	void Draw(Rasterizer& rasterizer, agg::path_storage& path, bool evenOdd,
		int unit)
	{
		fUnit = unit;
		rasterizer.clip_box(0, 0, kWidth * 3 / unit, kHeight);
		rasterizer.filling_rule(evenOdd
			? agg::fill_even_odd : agg::fill_non_zero);
		rasterizer.add_path(path);
		if (!rasterizer.rewind_scanlines())
			return;
		while (rasterizer.sweep_scanline(*this))
			;
	}

	// one more pixel and line: an edge may run along the end of the clip box
	unsigned char	fCovers[kHeight + 1][(kWidth + 1) * 3];

	// Drawing these may change pixels, B_OP_ALPHA makes 254 of 255.
	int				fEmptySpans;

private:
	unsigned char	fLine[(kWidth + 1) * 3];
	unsigned		fSpans;
	int				fUnit;
};


static bool
check(const char* name, const double* points, int count, bool evenOdd,
	bool verbose)
{
	agg::path_storage path;
	agg::path_storage widePath;
	for (int i = 0; i < count; i++) {
		const double x = points[i * 2];
		const double y = points[i * 2 + 1];
		if (i % 4 == 0) {
			path.move_to(x, y);
			widePath.move_to(x * 3, y);
		} else {
			path.line_to(x, y);
			widePath.line_to(x * 3, y);
		}
	}

	agg::rasterizer_scanline_aa_subpix<> rasterizer;
	agg::rasterizer_scanline_aa<> wideRasterizer;
	Covers covers;
	Covers expected;
	covers.Draw(rasterizer, path, evenOdd, 3);
	expected.Draw(wideRasterizer, widePath, evenOdd, 1);

	for (int y = 0; y <= kHeight; y++) {
		for (int x = 0; x <= kWidth; x++) {
			const unsigned char* is = covers.fCovers[y] + x * 3;
			const unsigned char* should = expected.fCovers[y] + x * 3;
			if (memcmp(is, should, 3) == 0)
				continue;
			if (verbose) {
				printf("FAIL: %s: pixel %d, %d is covered by (%d, %d, %d), "
					"expected (%d, %d, %d)\n", name, x, y, is[0], is[1], is[2],
					should[0], should[1], should[2]);
			}
			return false;
		}
	}
	if (covers.fEmptySpans != 0) {
		if (verbose)
			printf("FAIL: %s: spans without any cover\n", name);
		return false;
	}
	return true;
}


static unsigned
next_random(unsigned limit)
{
	static unsigned sState = 1;
	sState = sState * 1103515245 + 12345;
	return (sState >> 8) % limit;
}


int
main()
{
	const double third = 1.0 / 3;
	const double wholePixels[] = { 5, 1, 9, 1, 9, 4, 5, 4 };
	const double leftThird[] = { 5 + third, 1, 9, 1, 9, 4, 5 + third, 4 };
	const double leftTwoThirds[]
		= { 5 + 2 * third, 1, 9, 1, 9, 4, 5 + 2 * third, 4 };
	const double oneThird[]
		= { 5 + third, 1, 5 + 2 * third, 1, 5 + 2 * third, 4, 5 + third, 4 };
	const double thin[] = { 5.5, 1, 5.6, 1, 5.6, 4, 5.5, 4 };
	const double twoRects[] = { 2, 1, 9, 1, 9, 4, 2, 4,
		5 + third, 1, 7, 1, 7, 4, 5 + third, 4 };
	const double hole[] = { 2, 1, 9, 1, 9, 6, 2, 6, 4, 2, 7, 2, 7, 4, 4, 4 };

	int failures = 0;
	failures += !check("whole pixels", wholePixels, 4, false, true);
	failures += !check("from the second third", leftThird, 4, false, true);
	failures += !check("from the last third", leftTwoThirds, 4, false, true);
	failures += !check("one third", oneThird, 4, false, true);
	failures += !check("thin", thin, 4, false, true);
	failures += !check("even-odd", twoRects, 8, true, true);
	failures += !check("a hole", hole, 8, true, true);

	// Up to three random quadrilaterals or rects, on a grid of 1/3, 1/4, 1/256
	// pixel or anywhere, partly beyond the right and lower edge.
	int wrongShapes = 0;
	for (int i = 0; i < kRandomShapes; i++) {
		static const int kGrids[] = { 3, 4, 256, 100000 };
		const int grid = kGrids[next_random(4)];
		const unsigned width = 1 + next_random(kWidth + 10);
		const unsigned left = next_random(kWidth + 10 - width + 1);
		const int count = 4 * (1 + next_random(3));
		double points[24];
		for (int j = 0; j < count * 2; j += 2) {
			points[j] = left + (double)next_random(width * grid + 1) / grid;
			points[j + 1]
				= (double)next_random((kHeight + 4) * grid + 1) / grid;
		}
		if (next_random(2) == 0) {
			for (int j = 0; j < count * 2; j += 8) {
				points[j + 2] = points[j + 4];
				points[j + 3] = points[j + 1];
				points[j + 6] = points[j];
				points[j + 7] = points[j + 5];
			}
		}
		if (!check("random shape", points, count, next_random(2) == 0,
				wrongShapes == 0)) {
			wrongShapes++;
		}
	}
	printf("%d of %d random shapes are wrong\n", wrongShapes, kRandomShapes);

	if (failures > 0 || wrongShapes > 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
