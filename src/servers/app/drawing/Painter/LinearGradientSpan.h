/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef LINEAR_GRADIENT_SPAN_H
#define LINEAR_GRADIENT_SPAN_H


#include <math.h>

#include <agg_dda_line.h>
#include <agg_span_gradient.h>
#include <agg_span_interpolator_linear.h>


/*!	Span generator for linear gradients. It produces exactly what
	agg::span_gradient<ColorT, agg::span_interpolator_linear<>,
	agg::gradient_x, ColorArray> produces, without computing every pixel
	where the result is known:

	agg::gradient_x only uses the transformed x coordinate, which
	span_interpolator_linear steps with a DDA from the span's start to its
	end. The DDA is monotonic, and so is the mapping to a color index, so
	- if both ends map to the same index, the span is one color (vertical
	  gradients, and the parts of a shape beyond a gradient's ends);
	- if both ends and the length are those of the previous span, so are the
	  colors (the rows of a horizontal gradient). They are still in the
	  span: agg::render_scanline_aa() passes the same span_allocator buffer
	  each time (it is only reallocated to grow) and only reads it. So the
	  span allocator must not be replaced during the generator's lifetime.
	Spans with ends so far outside the gradient (very short gradients) that
	AGG's integer arithmetic would overflow are left to span_gradient.
*/
template<class ColorT, class ColorArray>
class LinearGradientSpan {
public:
	typedef ColorT color_type;
	typedef agg::span_interpolator_linear<> interpolator_type;

	enum {
		downscale_shift = interpolator_type::subpixel_shift
			- agg::gradient_subpixel_shift
	};

	LinearGradientSpan(interpolator_type& interpolator,
		const agg::gradient_x& function, const ColorArray& colors, double d1,
		double d2)
		:
		fGeneric(interpolator, function, colors, d1, d2),
		fTransform(interpolator.transformer()),
		fColors(colors),
		fD1(agg::iround(d1 * agg::gradient_subpixel_scale)),
		fD2(agg::iround(d2 * agg::gradient_subpixel_scale)),
		fLastSpan(NULL)
	{
	}

	void prepare()
	{
	}

	void generate(color_type* span, int x, int y, unsigned len)
	{
		// The ends as span_interpolator_linear::begin(x + 0.5, y + 0.5, len)
		// computes them; y is not needed for agg::gradient_x.
		double startX = x + 0.5;
		double startY = y + 0.5;
		double endX = startX + len;
		double endY = startY;
		fTransform.transform(&startX, &startY);
		fTransform.transform(&endX, &endY);
		startX *= interpolator_type::subpixel_scale;
		endX *= interpolator_type::subpixel_scale;
		if (!(fabs(startX) < kLimit && fabs(endX) < kLimit)) {
			fGeneric.generate(span, x, y, len);
			fLastSpan = NULL;
			return;
		}
		int start = agg::iround(startX);
		int end = agg::iround(endX);

		int index = _Index(start);
		if (index == _Index(end)) {
			const color_type color = fColors[index];
			for (unsigned i = 0; i < len; i++)
				span[i] = color;
			fLastSpan = NULL;
			return;
		}

		if (span == fLastSpan && len == fLastLength && start == fLastStart
			&& end == fLastEnd) {
			return;
		}

		agg::dda2_line_interpolator interpolator(start, end, len);
		for (unsigned i = 0; i < len; i++, ++interpolator)
			span[i] = fColors[_Index(interpolator.y())];
		fLastSpan = span;
		fLastLength = len;
		fLastStart = start;
		fLastEnd = end;
	}

private:
	//! The color index of span_gradient::generate() for a subpixel x.
	int _Index(int x) const
	{
		int dd = fD2 - fD1;
		if (dd < 1)
			dd = 1;
		int size = (int)fColors.size();
		int d = (agg::gradient_x::calculate(x >> downscale_shift, 0, fD2)
			- fD1) * size / dd;
		if (d < 0)
			d = 0;
		if (d >= size)
			d = size - 1;
		return d;
	}

private:
	typedef agg::span_gradient<ColorT, interpolator_type, agg::gradient_x,
		ColorArray> generic_type;

	// Ends below this (in subpixels) keep the DDA and _Index() from
	// overflowing (for d1 = 0 and up to 256 colors, as in app_server), so
	// both are monotonic.
	static const int			kLimit = 1 << 26;

	generic_type				fGeneric;
	const agg::trans_affine&	fTransform;
	const ColorArray&			fColors;
	int							fD1;
	int							fD2;

	// the last span generated with the DDA
	const color_type*			fLastSpan;
	unsigned					fLastLength;
	int							fLastStart;
	int							fLastEnd;
};


#endif // LINEAR_GRADIENT_SPAN_H
