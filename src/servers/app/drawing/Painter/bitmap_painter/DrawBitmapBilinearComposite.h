/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef DRAW_BITMAP_BILINEAR_COMPOSITE_H
#define DRAW_BITMAP_BILINEAR_COMPOSITE_H

#include <algorithm>

#include <StackOrHeapArray.h>

#include "CompositeRow.h"
#include "Painter.h"


/*!	Bilinear scaling with B_ALPHA_COMPOSITE of B_PIXEL_ALPHA, without transform
	and alpha mask. Draws the same pixels as DrawBitmapGeneric, but filters each
	source row only once, and then mixes two such rows for a destination row.
*/
struct DrawBitmapBilinearComposite {
	//! The two source pixels of a position; the second one has \a weight / 256.
	struct Tap {
		int32	first;
		int32	second;
		uint32	weight;
	};

	/*!	\a bitmap has only the pixels of the source rect. Returns false, with
		nothing drawn, if only DrawBitmapGeneric can draw this.
	*/
	static bool
	Draw(const Painter* painter, PainterAggInterface& aggInterface,
		agg::rendering_buffer& bitmap, BPoint offset, double scaleX,
		double scaleY, const BRect& destinationRect)
	{
		// The size of destinationRect may not fit an int32, but this does.
		const BRect rect = destinationRect & painter->ClippingRegion()->Frame();
		if (rect.left != floorf(rect.left) || rect.top != floorf(rect.top)
			|| rect.right != floorf(rect.right)
			|| rect.bottom != floorf(rect.bottom)) {
			// has antialiased edges
			return false;
		}
		if (!rect.IsValid())
			return true;

		const int32 left = (int32)rect.left;
		const int32 top = (int32)rect.top;
		const int32 right = (int32)rect.right;
		const int32 bottom = (int32)rect.bottom;
		const int32 width = right - left + 1;
		const int32 rowLength = width * 4;

		BStackOrHeapArray<Tap, 1024> taps(width);
		BStackOrHeapArray<uint16, 2 * 4096> rows(2 * rowLength);
		BStackOrHeapArray<uint8, 4096> mixed(rowLength);
		if (!taps.IsValid() || !rows.IsValid() || !mixed.IsValid())
			return false;

		// The same matrix and interpolator as in DrawBitmapGeneric, for the
		// same rounding of the positions.
		agg::trans_affine matrix;
		matrix *= agg::trans_affine_translation(
			offset.x - destinationRect.left, offset.y - destinationRect.top);
		matrix *= agg::trans_affine_scaling(scaleX, scaleY);
		matrix *= agg::trans_affine_translation(destinationRect.left,
			destinationRect.top);
		matrix.invert();
		agg::span_interpolator_linear<> interpolator(matrix);

		int x;
		int y;
		interpolator.begin(left + 0.5, top + 0.5, width);
		for (int32 i = 0; i < width; i++, ++interpolator) {
			interpolator.coordinates(&x, &y);
			taps[i] = MakeTap(x, bitmap.width());
		}

		renderer_base& renderer = aggInterface.fBaseRenderer;
		renderer.first_clip_box();
		do {
			const int32 x1 = max_c(renderer.xmin(), left);
			const int32 x2 = min_c(renderer.xmax(), right);
			const int32 y1 = max_c(renderer.ymin(), top);
			const int32 y2 = min_c(renderer.ymax(), bottom);
			if (x1 > x2)
				continue;
			const int32 count = x2 - x1 + 1;

			uint16* first = rows;
			uint16* second = first + rowLength;
			// the source rows they have
			int32 firstIndex = -1;
			int32 secondIndex = -1;
			for (int32 row = y1; row <= y2; row++) {
				interpolator.begin(left + 0.5, row + 0.5, width);
				interpolator.coordinates(&x, &y);
				const Tap tap = MakeTap(y, bitmap.height());
				if (tap.first == secondIndex) {
					std::swap(first, second);
					std::swap(firstIndex, secondIndex);
				}
				if (tap.first != firstIndex) {
					FilterRow(first, bitmap.row_ptr(tap.first),
						&taps[x1 - left], count);
					firstIndex = tap.first;
				}
				if (tap.second != secondIndex) {
					FilterRow(second, bitmap.row_ptr(tap.second),
						&taps[x1 - left], count);
					secondIndex = tap.second;
				}
				MixRows(mixed, first, second, tap.weight, count * 4);

				// the buffer may start at a renderer offset (layers)
				int bufferX = x1;
				int bufferY = row;
				renderer.translate_to_base_ren(bufferX, bufferY);
				composite_row(aggInterface.fBuffer.row_ptr(bufferY)
					+ bufferX * 4, mixed, count);
			}
		} while (renderer.next_clip_box());
		return true;
	}

private:
	//! Like agg::image_accessor_clone, repeats the pixels at the edges.
	static Tap
	MakeTap(int position, int32 size)
	{
		// from the center of a pixel to its index
		position -= agg::image_subpixel_scale / 2;
		const int32 index = position >> agg::image_subpixel_shift;
		Tap tap;
		tap.first = min_c(max_c(index, 0), size - 1);
		tap.second = min_c(max_c(index + 1, 0), size - 1);
		tap.weight = position & agg::image_subpixel_mask;
		return tap;
	}

	//! Scales a row horizontally. The results are exact, up to 255 * 256.
	static void
	FilterRow(uint16* out, const uint8* source, const Tap* taps, int32 count)
	{
		for (int32 i = 0; i < count; i++, out += 4) {
			const uint8* a = source + taps[i].first * 4;
			const uint8* b = source + taps[i].second * 4;
			const uint32 weight = taps[i].weight;
			const uint32 rest = 256 - weight;
			out[0] = a[0] * rest + b[0] * weight;
			out[1] = a[1] * rest + b[1] * weight;
			out[2] = a[2] * rest + b[2] * weight;
			out[3] = a[3] * rest + b[3] * weight;
		}
	}

	//! \a count is in channels. Kept simple for the compiler to vectorize.
	static void
	MixRows(uint8* __restrict out, const uint16* __restrict first,
		const uint16* __restrict second, uint32 weight, int32 count)
	{
		const uint32 rest = 256 - weight;
		for (int32 i = 0; i < count; i++)
			out[i] = (first[i] * rest + second[i] * weight + 32768) >> 16;
	}
};


#endif // DRAW_BITMAP_BILINEAR_COMPOSITE_H
