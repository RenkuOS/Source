/*
 * Copyright 2009, Christian Packmann.
 * Copyright 2008, Andrej Spielmann <andrej.spielmann@seh.ox.ac.uk>.
 * Copyright 2005-2014, Stephan Aßmus <superstippi@gmx.de>.
 * Copyright 2015, Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef DRAW_BITMAP_GENERIC_H
#define DRAW_BITMAP_GENERIC_H

#include "Painter.h"


struct Fill {};
struct Tile {};

template<typename PixFmt, typename Mode>
struct ImageAccessor {};

template<typename PixFmt>
struct ImageAccessor<PixFmt, Fill> {
	typedef agg::image_accessor_clone<PixFmt> type;
};

template<typename PixFmt>
struct ImageAccessor<PixFmt, Tile> {
	typedef agg::image_accessor_wrap<PixFmt,
		agg::wrap_mode_repeat, agg::wrap_mode_repeat> type;
};


/*!	agg::span_image_filter_rgba_bilinear without the taps whose weight is
	0. On an axis that is not scaled and lands on whole pixels the fraction
	is always 0 (ShadowBlur's stretched edges), so only two of the four
	taps count. Leaving out terms that add 0 changes nothing.
*/
template<class Source, class Interpolator>
class span_image_filter_rgba_bilinear_sparse
	: public agg::span_image_filter<Source, Interpolator> {
public:
	typedef agg::span_image_filter<Source, Interpolator> base_type;
	typedef typename Source::color_type color_type;
	typedef typename Source::order_type order_type;
	typedef typename color_type::value_type value_type;
	typedef typename color_type::calc_type calc_type;

	span_image_filter_rgba_bilinear_sparse(Source& source,
		Interpolator& interpolator)
		:
		base_type(source, interpolator, 0)
	{
	}

	void generate(color_type* span, int x, int y, unsigned len)
	{
		using namespace agg;
		base_type::interpolator().begin(x + base_type::filter_dx_dbl(),
			y + base_type::filter_dy_dbl(), len);
		do {
			int x_hr;
			int y_hr;
			base_type::interpolator().coordinates(&x_hr, &y_hr);
			x_hr -= base_type::filter_dx_int();
			y_hr -= base_type::filter_dy_int();
			const int x_lr = x_hr >> image_subpixel_shift;
			const int y_lr = y_hr >> image_subpixel_shift;
			x_hr &= image_subpixel_mask;
			y_hr &= image_subpixel_mask;

			calc_type fg[4];
			fg[0] = fg[1] = fg[2] = fg[3]
				= image_subpixel_scale * image_subpixel_scale / 2;

			const value_type* p
				= (const value_type*)base_type::source().span(x_lr, y_lr, 2);
			_Add(fg, p, (image_subpixel_scale - x_hr)
				* (image_subpixel_scale - y_hr));
			if (y_hr == 0) {
				if (x_hr != 0) {
					p = (const value_type*)base_type::source().next_x();
					_Add(fg, p, x_hr * image_subpixel_scale);
				}
			} else if (x_hr == 0) {
				p = (const value_type*)base_type::source().next_y();
				_Add(fg, p, image_subpixel_scale * y_hr);
			} else {
				p = (const value_type*)base_type::source().next_x();
				_Add(fg, p, x_hr * (image_subpixel_scale - y_hr));
				p = (const value_type*)base_type::source().next_y();
				_Add(fg, p, (image_subpixel_scale - x_hr) * y_hr);
				p = (const value_type*)base_type::source().next_x();
				_Add(fg, p, x_hr * y_hr);
			}

			const int shift = image_subpixel_shift * 2;
			span->r = value_type(fg[order_type::R] >> shift);
			span->g = value_type(fg[order_type::G] >> shift);
			span->b = value_type(fg[order_type::B] >> shift);
			span->a = value_type(fg[order_type::A] >> shift);

			++span;
			++base_type::interpolator();
		} while (--len);
	}

private:
	//! Adds \a weight times the four channels at \a p to \a fg.
	static void _Add(calc_type* fg, const value_type* p, unsigned weight)
	{
		fg[0] += weight * p[0];
		fg[1] += weight * p[1];
		fg[2] += weight * p[2];
		fg[3] += weight * p[3];
	}
};


template<typename FillMode>
struct DrawBitmapGeneric {
	static void
	Draw(const Painter* painter, PainterAggInterface& aggInterface,
		agg::rendering_buffer& bitmap, BPoint offset,
		double scaleX, double scaleY, BRect destinationRect, uint32 options)
	{
		// pixel format attached to bitmap
		typedef agg::pixfmt_bgra32 pixfmt_image;
		pixfmt_image pixf_img(bitmap);

		agg::trans_affine srcMatrix;
		// NOTE: R5 seems to ignore this offset when drawing bitmaps
		//	srcMatrix *= agg::trans_affine_translation(-actualBitmapRect.left,
		//		-actualBitmapRect.top);
		srcMatrix *= painter->Transform();

		agg::trans_affine imgMatrix;
		imgMatrix *= agg::trans_affine_translation(
			offset.x - destinationRect.left, offset.y - destinationRect.top);
		imgMatrix *= agg::trans_affine_scaling(scaleX, scaleY);
		imgMatrix *= agg::trans_affine_translation(destinationRect.left,
			destinationRect.top);
		imgMatrix *= painter->Transform();
		imgMatrix.invert();

		// image interpolator
		typedef agg::span_interpolator_linear<> interpolator_type;
		interpolator_type interpolator(imgMatrix);

		// scanline allocator
		agg::span_allocator<pixfmt_image::color_type> spanAllocator;

		// image accessor attached to pixel format of bitmap
		typedef
			typename ImageAccessor<pixfmt_image, FillMode>::type source_type;
		source_type source(pixf_img);

		// clip to the current clipping region's frame
		if (painter->IsIdentityTransform()) {
			destinationRect = destinationRect
				& painter->ClippingRegion()->Frame();
		}
		// convert to pixel coords (versus pixel indices)
		destinationRect.right++;
		destinationRect.bottom++;

		// path enclosing the bitmap
		agg::path_storage& path = aggInterface.fPath;
		rasterizer_type& rasterizer = aggInterface.fRasterizer;

		path.remove_all();
		path.move_to(destinationRect.left, destinationRect.top);
		path.line_to(destinationRect.right, destinationRect.top);
		path.line_to(destinationRect.right, destinationRect.bottom);
		path.line_to(destinationRect.left, destinationRect.bottom);
		path.close_polygon();

		agg::conv_transform<agg::path_storage> transformedPath(path,
			srcMatrix);
		rasterizer.reset();
		rasterizer.add_path(transformedPath);

		if ((options & B_FILTER_BITMAP_BILINEAR) != 0) {
			// image filter (bilinear)
			typedef span_image_filter_rgba_bilinear_sparse<
				source_type, interpolator_type> span_gen_type;
			span_gen_type spanGenerator(source, interpolator);

			// render the path with the bitmap as scanline fill
			if (aggInterface.fMaskedUnpackedScanline != NULL) {
				agg::render_scanlines_aa(rasterizer,
					*aggInterface.fMaskedUnpackedScanline,
					aggInterface.fBaseRenderer, spanAllocator, spanGenerator);
			} else {
				agg::render_scanlines_aa(rasterizer,
					aggInterface.fUnpackedScanline,
					aggInterface.fBaseRenderer, spanAllocator, spanGenerator);
			}
		} else {
			// image filter (nearest neighbor)
			typedef agg::span_image_filter_rgba_nn<
				source_type, interpolator_type> span_gen_type;
			span_gen_type spanGenerator(source, interpolator);

			// render the path with the bitmap as scanline fill
			if (aggInterface.fMaskedUnpackedScanline != NULL) {
				agg::render_scanlines_aa(rasterizer,
					*aggInterface.fMaskedUnpackedScanline,
					aggInterface.fBaseRenderer, spanAllocator, spanGenerator);
			} else {
				agg::render_scanlines_aa(rasterizer,
					aggInterface.fUnpackedScanline,
					aggInterface.fBaseRenderer, spanAllocator, spanGenerator);
			}
		}
	}
};


#endif // DRAW_BITMAP_GENERIC_H
