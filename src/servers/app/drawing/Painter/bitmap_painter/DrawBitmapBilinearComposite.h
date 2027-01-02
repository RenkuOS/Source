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
#include "DrawBitmapNoScale.h"
#include "Painter.h"


/*!	Bilinear scaling with B_ALPHA_COMPOSITE of B_PIXEL_ALPHA, with or without an
	alpha mask. A transform may only translate and scale. Draws the same pixels
	as DrawBitmapGeneric, but filters each source row only once, and then mixes
	two such rows for a destination row.
*/
struct DrawBitmapBilinearComposite {
	/*!	The two source pixels of a position: neighbors, unless there is only one
		pixel. Their weights add up to 256. They are repeated for each channel,
		first those of the first pixel, then those of the second.
	*/
	struct Tap {
		int32	first;
		int32	second;
		uint16	weights[8];
	};

	/*!	\a bitmap has only the pixels of the source rect. Returns false, with
		nothing drawn, if only DrawBitmapGeneric can draw this.
	*/
	static bool
	Draw(const Painter* painter, PainterAggInterface& aggInterface,
		agg::rendering_buffer& bitmap, BPoint offset, double scaleX,
		double scaleY, const BRect& destinationRect)
	{
		const agg::trans_affine& transform = painter->Transform();
		if (transform.shx != 0.0 || transform.shy != 0.0
			|| !(transform.sx > 0.0) || !(transform.sy > 0.0)) {
			return false;
		}

		// The path that DrawBitmapGeneric fills
		const BRect frame = painter->ClippingRegion()->Frame();
		BRect rect = destinationRect;
		if (painter->IsIdentityTransform())
			rect = rect & frame;
		double pathLeft = rect.left;
		double pathTop = rect.top;
		double pathRight = ++rect.right;
		double pathBottom = ++rect.bottom;
		transform.transform(&pathLeft, &pathTop);
		transform.transform(&pathRight, &pathBottom);

		// The size of the path may not fit an int, but its visible part does.
		pathLeft = max_c(pathLeft, frame.left);
		pathTop = max_c(pathTop, frame.top);
		pathRight = min_c(pathRight, frame.right + 1);
		pathBottom = min_c(pathBottom, frame.bottom + 1);
		if (!(pathLeft < pathRight && pathTop < pathBottom))
			return true;

		// The edges as the rasterizer rounds them
		const int leftEdge = agg::iround(pathLeft * agg::poly_subpixel_scale);
		const int topEdge = agg::iround(pathTop * agg::poly_subpixel_scale);
		const int rightEdge = agg::iround(pathRight * agg::poly_subpixel_scale);
		const int bottomEdge
			= agg::iround(pathBottom * agg::poly_subpixel_scale);
		if (((leftEdge | topEdge | rightEdge | bottomEdge)
				& agg::poly_subpixel_mask) != 0) {
			// has antialiased edges
			return false;
		}

		const int32 left = leftEdge >> agg::poly_subpixel_shift;
		const int32 top = topEdge >> agg::poly_subpixel_shift;
		const int32 right = (rightEdge >> agg::poly_subpixel_shift) - 1;
		const int32 bottom = (bottomEdge >> agg::poly_subpixel_shift) - 1;
		if (left > right || top > bottom)
			return true;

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
		matrix *= transform;
		matrix.invert();
		agg::span_interpolator_linear<> interpolator(matrix);

		int x;
		int y;
		interpolator.begin(left + 0.5, top + 0.5, width);
		for (int32 i = 0; i < width; i++, ++interpolator) {
			interpolator.coordinates(&x, &y);
			taps[i] = MakeTap(x, bitmap.width());
		}

		const agg::clipped_alpha_mask* mask
			= aggInterface.fMaskedUnpackedScanline != NULL
				? aggInterface.fClippedAlphaMask : NULL;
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
				MixRows(mixed, first, second, tap.weights[0], tap.weights[4],
					count * 4);

				// the buffer may start at a renderer offset (layers)
				int bufferX = x1;
				int bufferY = row;
				renderer.translate_to_base_ren(bufferX, bufferY);
				uint8* destination = aggInterface.fBuffer.row_ptr(bufferY)
					+ bufferX * 4;
				if (mask != NULL) {
					MaskedRow().Blend(mask, x1, row, destination, mixed, count);
				} else
					composite_row(destination, mixed, count);
			}
		} while (renderer.next_clip_box());
		return true;
	}

private:
	//! Blends rows as unscaled bitmaps with an alpha mask do.
	struct MaskedRow : Bgr32AlphaCompositeMasked {
		void
		Blend(const agg::clipped_alpha_mask* mask, int32 x, int32 y,
			uint8* destination, const uint8* source, int32 count)
		{
			fAlphaMask = mask;
			fRect.left = x;
			fRect.top = y;
			BlendRow(destination, source, count);
		}
	};

	/*!	Like agg::image_accessor_clone, repeats the pixels at the edges, but by
		giving all the weight to one pixel of the first or last two.
	*/
	static Tap
	MakeTap(int position, int32 size)
	{
		// from the center of a pixel to its index
		position -= agg::image_subpixel_scale / 2;
		int32 index = position >> agg::image_subpixel_shift;
		uint16 weight = position & agg::image_subpixel_mask;
		if (index < 0 || size == 1) {
			index = 0;
			weight = 0;
		} else if (index > size - 2) {
			index = size - 2;
			weight = 256;
		}

		Tap tap;
		tap.first = index;
		tap.second = min_c(index + 1, size - 1);
		for (int32 i = 0; i < 4; i++) {
			tap.weights[i] = 256 - weight;
			tap.weights[i + 4] = weight;
		}
		return tap;
	}

	//! Scales a row horizontally. The results are exact, up to 255 * 256.
	static void
	FilterRow(uint16* out, const uint8* source, const Tap* taps, int32 count)
	{
		if (taps[0].first == taps[0].second) {
			// One pixel to stretch, as in the edges of WebKit's shadows. Its
			// two weights add up to 256.
			const uint16 pixel[4] = { (uint16)(source[0] * 256),
				(uint16)(source[1] * 256), (uint16)(source[2] * 256),
				(uint16)(source[3] * 256) };
			for (int32 i = 0; i < count; i++, out += 4)
				memcpy(out, pixel, sizeof(pixel));
			return;
		}

		for (int32 i = 0; i < count; i++, out += 4) {
			// Both pixels at once, and 16 bit are enough for the exact sums.
			const uint8* pixels = source + taps[i].first * 4;
			const uint16* weights = taps[i].weights;
#if defined(__SSE2__)
			__m128i products = _mm_mullo_epi16(
				_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)pixels),
					_mm_setzero_si128()),
				_mm_loadu_si128((const __m128i*)weights));
			_mm_storel_epi64((__m128i*)out,
				_mm_add_epi16(products, _mm_srli_si128(products, 8)));
#elif defined(__aarch64__)
			uint16x8_t products = vmulq_u16(vmovl_u8(vld1_u8(pixels)),
				vld1q_u16(weights));
			vst1_u16(out, vadd_u16(vget_low_u16(products),
				vget_high_u16(products)));
#else
			const uint32 rest = weights[0];
			const uint32 weight = weights[4];
			out[0] = pixels[0] * rest + pixels[4] * weight;
			out[1] = pixels[1] * rest + pixels[5] * weight;
			out[2] = pixels[2] * rest + pixels[6] * weight;
			out[3] = pixels[3] * rest + pixels[7] * weight;
#endif
		}
	}

	//! \a count is in channels.
	static void
	MixRows(uint8* __restrict out, const uint16* __restrict first,
		const uint16* __restrict second, uint32 rest, uint32 weight,
		int32 count)
	{
		int32 i = 0;
#if defined(__SSE2__)
		for (; i + 16 <= count; i += 16) {
			_mm_storeu_si128((__m128i*)(out + i), _mm_packus_epi16(
				MixHalf(first + i, second + i, rest, weight),
				MixHalf(first + i + 8, second + i + 8, rest, weight)));
		}
#elif defined(__aarch64__)
		for (; i + 16 <= count; i += 16) {
			vst1q_u8(out + i, vcombine_u8(
				MixHalf(first + i, second + i, rest, weight),
				MixHalf(first + i + 8, second + i + 8, rest, weight)));
		}
#endif
		for (; i < count; i++)
			out[i] = (first[i] * rest + second[i] * weight + 32768) >> 16;
	}

#if defined(__SSE2__)
	/*!	MixRows() for eight channels. _mm_madd_epi16() is signed, so the inputs
		are lowered by 32768. As the weights add up to 256, this lowers each
		exact 32 bit sum by 32768 * 256, which is added again.
	*/
	static inline __m128i
	MixHalf(const uint16* first, const uint16* second, uint32 rest,
		uint32 weight)
	{
		const __m128i bias = _mm_set1_epi16(-32768);
		const __m128i weights = _mm_set1_epi32(rest | (weight << 16));
		const __m128i round = _mm_set1_epi32(32768 * 256 + 32768);
		__m128i a = _mm_xor_si128(_mm_loadu_si128((const __m128i*)first), bias);
		__m128i b = _mm_xor_si128(_mm_loadu_si128((const __m128i*)second),
			bias);
		__m128i low = _mm_madd_epi16(_mm_unpacklo_epi16(a, b), weights);
		__m128i high = _mm_madd_epi16(_mm_unpackhi_epi16(a, b), weights);
		return _mm_packs_epi32(_mm_srli_epi32(_mm_add_epi32(low, round), 16),
			_mm_srli_epi32(_mm_add_epi32(high, round), 16));
	}
#elif defined(__aarch64__)
	/*!	MixRows() for eight channels. The 32 bit sums are exact, and
		vrshrn_n_u32() adds the 32768.
	*/
	static inline uint8x8_t
	MixHalf(const uint16* first, const uint16* second, uint32 rest,
		uint32 weight)
	{
		uint16x8_t a = vld1q_u16(first);
		uint16x8_t b = vld1q_u16(second);
		uint32x4_t low = vmlal_n_u16(vmull_n_u16(vget_low_u16(a), rest),
			vget_low_u16(b), weight);
		uint32x4_t high = vmlal_n_u16(vmull_n_u16(vget_high_u16(a), rest),
			vget_high_u16(b), weight);
		return vmovn_u16(vcombine_u16(vrshrn_n_u32(low, 16),
			vrshrn_n_u32(high, 16)));
	}
#endif
};


#endif // DRAW_BITMAP_BILINEAR_COMPOSITE_H
