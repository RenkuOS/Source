/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that app_server's LinearGradientSpan produces the same colors as
	AGG's span_gradient with agg::gradient_x, which app_server used before.

	Both generators get the same sequence of spans: the rows of rects (which
	repeat, so earlier colors are reused), rows of random spans, single
	pixels and long spans, for linear gradients at many angles (exactly and nearly
	horizontal or vertical, diagonal, reversed, zero length), with an
	identity, translating, scaling, rotating or shearing view transform.
	The transform is built as Painter::_CalcLinearGradientTransform() does.
	Like agg::render_scanline_aa(), the test passes the same buffer for every
	span and only reads it, but now and then switches to another buffer (as
	when the span allocator grows).
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <agg_array.h>
#include <agg_color_rgba.h>
#include <agg_span_gradient.h>
#include <agg_span_interpolator_linear.h>
#include <agg_trans_affine.h>

#include "LinearGradientSpan.h"


typedef agg::span_interpolator_linear<> interpolator_type;
typedef agg::pod_auto_array<agg::rgba8, 256> color_array_type;
typedef agg::span_gradient<agg::rgba8, interpolator_type, agg::gradient_x,
	color_array_type> reference_type;
typedef LinearGradientSpan<agg::rgba8, color_array_type> test_type;

static const int kMaxLength = 2200;


static unsigned sSeed = 1;


static unsigned
random_value()
{
	// xorshift32
	sSeed ^= sSeed << 13;
	sSeed ^= sSeed >> 17;
	sSeed ^= sSeed << 5;
	return sSeed;
}


static int
random_range(int min, int max)
{
	return min + (int)(random_value() % (unsigned)(max - min + 1));
}


static double
random_double(double min, double max)
{
	return min + (max - min) * (random_value() / 4294967295.0);
}


//! As Painter::_CalcLinearGradientTransform(), with BPoint's floats.
static void
gradient_transform(float startX, float startY, float endX, float endY,
	const agg::trans_affine& view, agg::trans_affine& matrix)
{
	float dx = endX - startX;
	float dy = endY - startY;

	matrix.reset();
	matrix *= agg::trans_affine_scaling(sqrt(dx * dx + dy * dy) / 100.0f);
	matrix *= agg::trans_affine_rotation(atan2(dy, dx));
	matrix *= agg::trans_affine_translation(startX, startY);
	matrix *= view;
	matrix.invert();
}


static void
random_view(int kind, agg::trans_affine& view)
{
	view.reset();
	switch (kind) {
		case 0:
			break;
		case 1:
			view *= agg::trans_affine_translation(random_range(-50, 50),
				random_range(-50, 50));
			break;
		case 2:
			view *= agg::trans_affine_translation(random_double(-50, 50),
				random_double(-50, 50));
			break;
		case 3:
			view *= agg::trans_affine_scaling(random_double(0.3, 3),
				random_double(0.3, 3));
			break;
		case 4:
			view *= agg::trans_affine_rotation(random_double(-3.2, 3.2));
			view *= agg::trans_affine_translation(random_double(-9, 9), 0);
			break;
		case 5:
			view *= agg::trans_affine_skewing(random_double(-0.5, 0.5), 0);
			break;
		default:
			// a shear too small to move anything
			view.shx = 1e-30;
			break;
	}
}


//! Returns the end point of a gradient from \a start with a typical angle.
static void
random_end(float startX, float startY, float& endX, float& endY)
{
	float length = random_range(0, 3) == 0
		? random_double(0, 4) : random_double(4, 2000);
	double angle;
	switch (random_value() % 8) {
		case 0:
			angle = 0;
			break;
		case 1:
			angle = M_PI / 2;
			break;
		case 2:
			angle = M_PI;
			break;
		case 3:
			angle = -M_PI / 2;
			break;
		case 4:
			// within 0.1 degrees of an axis
			angle = random_range(0, 3) * M_PI / 2
				+ random_double(-0.1, 0.1) * M_PI / 180;
			break;
		case 5:
			angle = random_range(-1, 1) * M_PI / 4;
			break;
		default:
			angle = random_double(-M_PI, M_PI);
			break;
	}
	endX = startX + length * cos(angle);
	endY = startY + length * sin(angle);
	if (random_range(0, 7) == 0) {
		// exactly vertical or horizontal with integer coordinates
		endX = random_range(0, 1) ? startX : (int)endX;
		endY = endX == startX ? (int)endY : startY;
	}
}


int
main(int argc, char** argv)
{
	int cases = argc > 1 ? atoi(argv[1]) : 20000;

	static agg::rgba8 reference[kMaxLength];
	static agg::rgba8 testBuffers[2][kMaxLength];
	agg::rgba8* test = testBuffers[0];
	long long spans = 0;
	long long uniformSpans = 0;
	long long pixels = 0;
	int failures = 0;

	for (int c = 0; c < cases && failures < 10; c++) {
		sSeed = 0x9e3779b9u * (c + 1);

		color_array_type colors;
		for (unsigned i = 0; i < colors.size(); i++) {
			colors[i] = agg::rgba8(random_value() & 0xff,
				random_value() & 0xff, random_value() & 0xff,
				random_value() & 0xff);
		}

		agg::trans_affine view;
		random_view(random_range(0, 6), view);
		float startX = random_range(-100, 1000) + (random_range(0, 1)
			? 0 : random_double(0, 1));
		float startY = random_range(-100, 1000) + (random_range(0, 1)
			? 0 : random_double(0, 1));
		float endX, endY;
		random_end(startX, startY, endX, endY);
		agg::trans_affine matrix;
		gradient_transform(startX, startY, endX, endY, view, matrix);

		agg::gradient_x function;
		interpolator_type referenceInterpolator(matrix);
		interpolator_type testInterpolator(matrix);
		reference_type referenceSpan(referenceInterpolator, function, colors,
			0, 100);
		test_type testSpan(testInterpolator, function, colors, 0, 100);

		// a few shapes per gradient
		for (int shape = 0; shape < 4; shape++) {
			int kind = random_range(0, 3);
			int x = random_range(-200, 1900);
			int y = random_range(-200, 1100);
			int length = random_range(0, 3) == 0 ? random_range(1, 4)
				: random_range(1, kind == 3 ? kMaxLength : 400);
			int rows = random_range(1, 40);
			for (int row = 0; row < rows; row++) {
				int spanX = x;
				int spanLength = length;
				if (kind == 1) {
					// a shape that is not a rect
					spanX = x + random_range(-3, 3);
					spanLength = random_range(1, length);
				} else if (kind == 2 && random_range(0, 3) == 0) {
					// a rect with an occasional other span in between
					spanX = random_range(-200, 1900);
					spanLength = random_range(1, 64);
				}
				if (random_range(0, 15) == 0)
					test = testBuffers[test == testBuffers[0] ? 1 : 0];
				referenceSpan.generate(reference, spanX, y + row, spanLength);
				testSpan.generate(test, spanX, y + row, spanLength);
				spans++;
				pixels += spanLength;
				bool uniform = true;
				for (int i = 1; i < spanLength; i++) {
					if (memcmp(&reference[i], &reference[0],
							sizeof(agg::rgba8)) != 0) {
						uniform = false;
						break;
					}
				}
				if (uniform)
					uniformSpans++;
				if (memcmp(reference, test, spanLength * sizeof(agg::rgba8))
						!= 0) {
					int i = 0;
					while (memcmp(&reference[i], &test[i],
							sizeof(agg::rgba8)) == 0)
						i++;
					printf("FAIL case %d: gradient (%g,%g)-(%g,%g), span x %d"
						" y %d length %d: pixel %d differs\n", c, startX,
						startY, endX, endY, spanX, y + row, spanLength, i);
					failures++;
					break;
				}
			}
		}
	}

	printf("%lld spans (%lld one color), %lld pixels\n", spans, uniformSpans,
		pixels);
	if (failures > 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
