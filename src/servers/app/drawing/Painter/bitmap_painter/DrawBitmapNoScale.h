/*
 * Copyright 2009, Christian Packmann.
 * Copyright 2008, Andrej Spielmann <andrej.spielmann@seh.ox.ac.uk>.
 * Copyright 2005-2014, Stephan Aßmus <superstippi@gmx.de>.
 * Copyright 2015, Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef DRAW_BITMAP_NO_SCALE_H
#define DRAW_BITMAP_NO_SCALE_H

#include "CompositeRow.h"
#include "DrawingMode.h"
#include "IntPoint.h"
#include "IntRect.h"
#include "Painter.h"
#include "ParallelRows.h"
#include "SystemPalette.h"


template<class BlendType>
struct DrawBitmapNoScale {
public:
	// A BlendType that sets this to true only reads its arguments in
	// BlendRow(), so that rows can be blended on several threads at once.
	static const bool kIndependentRows = false;

	struct Rows {
		DrawBitmapNoScale*	self;
		uint8*				dst;
		const uint8*		src;
		uint32				dstBPR;
		uint32				srcBPR;
		int32				width;
	};

	static void
	BlendRows(void* cookie, int32 first, int32 count)
	{
		const Rows& rows = *(const Rows*)cookie;
		uint8* dst = rows.dst + (size_t)first * rows.dstBPR;
		const uint8* src = rows.src + (size_t)first * rows.srcBPR;
		for (int32 i = 0; i < count; i++) {
			static_cast<BlendType*>(rows.self)->BlendRow(dst, src,
				rows.width);
			dst += rows.dstBPR;
			src += rows.srcBPR;
		}
	}

	/*!	With \a tile, the bitmap repeats in both directions, like
		agg::wrap_mode_repeat does in the generic path.
	*/
	void
	Draw(PainterAggInterface& aggInterface, agg::rendering_buffer& bitmap,
		uint32 bytesPerSourcePixel, IntPoint offset, BRect destinationRect,
		bool tile = false)
	{
		// NOTE: unless tiling, this would crash if destinationRect was large
		// enough to read outside the bitmap, so make sure this is not the case
		// before calling this function!
		uint8* dst = aggInterface.fBuffer.row_ptr(0);
		const uint32 dstBPR = aggInterface.fBuffer.stride();

		const uint8* src = bitmap.row_ptr(0);
		const uint32 srcBPR = bitmap.stride();

		const int32 left = (int32)destinationRect.left;
		const int32 top = (int32)destinationRect.top;
		const int32 right = (int32)destinationRect.right;
		const int32 bottom = (int32)destinationRect.bottom;

#if DEBUG_DRAW_BITMAP
	if (left - offset.x < 0
		|| left  - offset.x >= (int32)bitmap.width()
		|| right - offset.x >= (int32)srcBuffer.width()
		|| top - offset.y < 0
		|| top - offset.y >= (int32)bitmap.height()
		|| bottom - offset.y >= (int32)bitmap.height()) {
		char message[256];
		sprintf(message, "reading outside of bitmap (%ld, %ld, %ld, %ld) "
				"(%d, %d) (%ld, %ld)",
			left - offset.x, top - offset.y,
			right - offset.x, bottom - offset.y,
			bitmap.width(), bitmap.height(), offset.x, offset.y);
		debugger(message);
	}
#endif

		fColorMap = SystemPalette();
		fAlphaMask = aggInterface.fClippedAlphaMask;
		renderer_base& baseRenderer = aggInterface.fBaseRenderer;

		// copy rects, iterate over clipping boxes
		baseRenderer.first_clip_box();
		do {
			fRect.left  = max_c(baseRenderer.xmin(), left);
			fRect.right = min_c(baseRenderer.xmax(), right);
			if (fRect.left <= fRect.right) {
				fRect.top    = max_c(baseRenderer.ymin(), top);
				fRect.bottom = min_c(baseRenderer.ymax(), bottom);
				if (fRect.top <= fRect.bottom) {
					// fRect is in renderer coordinates, the buffer may start
					// at a renderer offset (alpha mask canvases)
					int x = fRect.left;
					int y = fRect.top;
					baseRenderer.translate_to_base_ren(x, y);
					uint8* dstHandle = dst + y * dstBPR + x * 4;

					if (tile) {
						_DrawTiled(bitmap, bytesPerSourcePixel, offset,
							dstHandle, dstBPR);
						continue;
					}

					const uint8* srcHandle = src
						+ (fRect.top  - offset.y) * srcBPR
						+ (fRect.left - offset.x) * bytesPerSourcePixel;

					// large areas (video frames) on several cores
					int32 width = fRect.right - fRect.left + 1;
					int32 count = fRect.bottom - fRect.top + 1;
					if (BlendType::kIndependentRows) {
						Rows rows = { this, dstHandle, srcHandle, dstBPR,
							srcBPR, width };
						if (parallel_rows(count, (size_t)width * 4 * count,
								BlendRows, &rows)) {
							continue;
						}
					}

					for (; fRect.top <= fRect.bottom; fRect.top++) {
						static_cast<BlendType*>(this)->BlendRow(dstHandle,
							srcHandle, fRect.right - fRect.left + 1);

						dstHandle += dstBPR;
						srcHandle += srcBPR;
					}
				}
			}
		} while (baseRenderer.next_clip_box());
	}

private:
	static int32
	_Wrap(int32 value, int32 size)
	{
		value %= size;
		return value < 0 ? value + size : value;
	}

	//! Blends fRect, cut into runs that do not wrap around the bitmap.
	void
	_DrawTiled(agg::rendering_buffer& bitmap, uint32 bytesPerSourcePixel,
		IntPoint offset, uint8* dstHandle, uint32 dstBPR)
	{
		const int32 width = bitmap.width();
		const int32 height = bitmap.height();
		const int32 left = fRect.left;

		// Narrow tiles (WebKit's 6x6 fill color) would give one short
		// BlendRow() per tile width. Repeat the tile row into a buffer
		// instead and blend up to kRunLength pixels per call; every
		// BlendType that tiles blends pixel by pixel, so the result is
		// the same.
		static const int32 kNarrowTile = 32;
		static const int32 kRunLength = 512;
		// 2 KB of stack, also for wide tiles that do not use it
		uint32 run[kRunLength];
		const int32 rowWidth = fRect.right - left + 1;
		const bool narrow = bytesPerSourcePixel == 4 && width < kNarrowTile
			&& rowWidth > width;
		const int32 runWidth = min_c(rowWidth, kRunLength);
		// a multiple of the tile width keeps the phase from run[0]
		const int32 period = runWidth == rowWidth
			? runWidth : kRunLength - kRunLength % width;

		for (; fRect.top <= fRect.bottom; fRect.top++) {
			const uint8* srcRow
				= bitmap.row_ptr(_Wrap(fRect.top - offset.y, height));
			int32 sourceX = _Wrap(left - offset.x, width);
			uint8* d = dstHandle;
			if (narrow) {
				// one tile period from sourceX, then doubled
				int32 filled = width - sourceX;
				memcpy(run, srcRow + sourceX * 4, filled * 4);
				memcpy(run + filled, srcRow, sourceX * 4);
				for (filled = width; filled < runWidth;) {
					int32 count = min_c(filled, runWidth - filled);
					memcpy(run + filled, run, count * 4);
					filled += count;
				}
				for (fRect.left = left; fRect.left <= fRect.right;) {
					int32 count = min_c(period, fRect.right - fRect.left + 1);
					static_cast<BlendType*>(this)->BlendRow(d,
						(const uint8*)run, count);
					d += count * 4;
					fRect.left += count;
				}
				dstHandle += dstBPR;
				continue;
			}
			for (fRect.left = left; fRect.left <= fRect.right;) {
				int32 count = min_c(width - sourceX,
					fRect.right - fRect.left + 1);
				static_cast<BlendType*>(this)->BlendRow(d,
					srcRow + sourceX * bytesPerSourcePixel, count);
				d += count * 4;
				fRect.left += count;
				sourceX = 0;
			}
			dstHandle += dstBPR;
		}
	}

protected:
	IntRect fRect;
	const rgb_color* fColorMap;
	const agg::clipped_alpha_mask* fAlphaMask;
};


struct CMap8Copy : public DrawBitmapNoScale<CMap8Copy>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		uint32* d = (uint32*)dst;
		const uint8* s = src;
		while (numPixels--) {
			const rgb_color c = fColorMap[*s++];
			*d++ = (c.alpha << 24) | (c.red << 16) | (c.green << 8) | (c.blue);
		}
	}
};


struct CMap8Over : public DrawBitmapNoScale<CMap8Over>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		uint32* d = (uint32*)dst;
		const uint8* s = src;
		while (numPixels--) {
			const rgb_color c = fColorMap[*s++];
			if (c.alpha)
				*d = (c.alpha << 24) | (c.red << 16)
					| (c.green << 8) | (c.blue);
			d++;
		}
	}
};


struct Bgr32Copy : public DrawBitmapNoScale<Bgr32Copy>
{
	static const bool kIndependentRows = true;

	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		memcpy(dst, src, numPixels * 4);
	}
};


//! B_OP_COPY of an opaque pattern: the source color, alpha set to 255.
struct Bgr32CopyOpaque : public DrawBitmapNoScale<Bgr32CopyOpaque>
{
	static const bool kIndependentRows = true;

	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		// as ASSIGN_OVER() in blend_color_hspan_copy_solid()
		while (numPixels--) {
			dst[0] = src[0];
			dst[1] = src[1];
			dst[2] = src[2];
			dst[3] = 255;
			dst += 4;
			src += 4;
		}
	}
};


struct Bgr32Over : public DrawBitmapNoScale<Bgr32Over>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		uint32* d = (uint32*)dst;
		uint32* s = (uint32*)src;
		while (numPixels--) {
			if (*s != B_TRANSPARENT_MAGIC_RGBA32)
				*(uint32*)d = *(uint32*)s;
			d++;
			s++;
		}
	}
};


struct Bgr32Alpha : public DrawBitmapNoScale<Bgr32Alpha>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		uint32* d = (uint32*)dst;
		int32 bytes = numPixels * 4;
		uint8 buffer[bytes];
		uint8* b = buffer;
		while (numPixels--) {
			if (src[3] == 255) {
				*(uint32*)b = *(uint32*)src;
			} else {
				*(uint32*)b = *d;
				b[0] = ((src[0] - b[0]) * src[3] + (b[0] << 8)) >> 8;
				b[1] = ((src[1] - b[1]) * src[3] + (b[1] << 8)) >> 8;
				b[2] = ((src[2] - b[2]) * src[3] + (b[2] << 8)) >> 8;
			}
			d++;
			b += 4;
			src += 4;
		}
		memcpy(dst, buffer, bytes);
	}
};


struct Bgr32AlphaComposite : public DrawBitmapNoScale<Bgr32AlphaComposite>
{
	static const bool kIndependentRows = true;

	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		// the same math as blend_color_hspan_alpha_pc() at full cover
		composite_row(dst, src, numPixels);
	}
};


//! B_ALPHA_COMPOSITE of B_PIXEL_ALPHA through an alpha mask.
struct Bgr32AlphaCompositeMasked
	: public DrawBitmapNoScale<Bgr32AlphaCompositeMasked>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		// the covers the generic path's masked scanline has: full cover
		// combined with the mask
		uint8 covers[numPixels];
		memset(covers, 255, numPixels);
		fAlphaMask->combine_hspan(fRect.left, fRect.top, covers, numPixels);

		// the same math as blend_color_hspan_alpha_pc() with covers
		for (int32 i = 0; i < numPixels; i++, dst += 4, src += 4) {
			uint16 alpha = src[3] * covers[i];
			if (alpha == 255 * 255)
				*(uint32*)dst = *(const uint32*)src;
			else if (alpha != 0)
				BLEND_COMPOSITE16(dst, src[2], src[1], src[0], alpha);
		}
	}
};


struct Bgr32CopyMasked : public DrawBitmapNoScale<Bgr32CopyMasked>
{
	void BlendRow(uint8* dst, const uint8* src, int32 numPixels)
	{
		uint8 covers[numPixels];
		fAlphaMask->get_hspan(fRect.left, fRect.top, covers, numPixels);

		uint32* destination = (uint32*)dst;
		uint32* source = (uint32*)src;
		uint8* mask = (uint8*)&covers[0];

		while (numPixels--) {
			if (*mask == 255)
				*destination = *source;
			else if (*mask != 0) {
				// the same math as blend_color_hspan_copy_solid(), but a full
				// cover copies the alpha channel, so blend that, too
				uint8* d = (uint8*)destination;
				const uint8* s = (const uint8*)source;
				const int32 alpha = d[3];
				BLEND(d, s[2], s[1], s[0], *mask);
				d[3] = ((s[3] - alpha) * *mask + (alpha << 8)) >> 8;
			}
			destination++;
			source++;
			mask++;
		}
	}
};


#endif // DRAW_BITMAP_NO_SCALE_H
