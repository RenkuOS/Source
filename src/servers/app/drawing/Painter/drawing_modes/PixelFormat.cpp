/*
 * Copyright 2005, Stephan Aßmus <superstippi@gmx.de>.
 * Copyright 2008, Andrej Spielmann <andrej.spielmann@seh.ox.ac.uk>
 * All rights reserved. Distributed under the terms of the MIT License.
 *
 * Copyright 2002-2004 Maxim Shemanarev (http://www.antigrain.com)
 *
 * A class implementing the AGG "pixel format" interface which maintains
 * a PatternHandler and pointers to blending functions implementing the
 * different BeOS "drawing_modes".
 *
 */

#include "PixelFormat.h"

#include <stdio.h>

#include "DrawingModeAdd.h"
#include "DrawingModeAlphaCC.h"
#include "DrawingModeAlphaCO.h"
#include "DrawingModeAlphaCOSolid.h"
#include "DrawingModeAlphaPC.h"
#include "DrawingModeAlphaPCSolid.h"
#include "DrawingModeAlphaPO.h"
#include "DrawingModeAlphaPOSolid.h"
#include "DrawingModeBlend.h"
#include "DrawingModeCopy.h"
#include "DrawingModeCopySolid.h"
#include "DrawingModeErase.h"
#include "DrawingModeInvert.h"
#include "DrawingModeMin.h"
#include "DrawingModeMax.h"
#include "DrawingModeOver.h"
#include "DrawingModeOverSolid.h"
#include "DrawingModeSelect.h"
#include "DrawingModeSubtract.h"

#include "DrawingModeAddSUBPIX.h"
#include "DrawingModeAlphaCCSUBPIX.h"
#include "DrawingModeAlphaCOSUBPIX.h"
#include "DrawingModeAlphaCOSolidSUBPIX.h"
#include "DrawingModeAlphaPCSUBPIX.h"
#include "DrawingModeAlphaPOSUBPIX.h"
#include "DrawingModeAlphaPOSolidSUBPIX.h"
#include "DrawingModeBlendSUBPIX.h"
#include "DrawingModeCopySUBPIX.h"
#include "DrawingModeCopySolidSUBPIX.h"
#include "DrawingModeEraseSUBPIX.h"
#include "DrawingModeInvertSUBPIX.h"
#include "DrawingModeMinSUBPIX.h"
#include "DrawingModeMaxSUBPIX.h"
#include "DrawingModeOverSUBPIX.h"
#include "DrawingModeOverSolidSUBPIX.h"
#include "DrawingModeSelectSUBPIX.h"
#include "DrawingModeSubtractSUBPIX.h"

#include "PatternHandler.h"

// blend_pixel_empty
void
blend_pixel_empty(int x, int y, const color_type& c, uint8 cover,
				  agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_pixel_empty()\n");
}

// blend_hline_empty
void
blend_hline_empty(int x, int y, unsigned len,
				  const color_type& c, uint8 cover,
				  agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_hline_empty()\n");
}

// blend_vline_empty
void
blend_vline_empty(int x, int y, unsigned len,
				  const color_type& c, uint8 cover,
				  agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_vline_empty()\n");
}

// blend_solid_hspan_empty
void
blend_solid_hspan_empty(int x, int y, unsigned len,
						const color_type& c, const uint8* covers,
						agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_solid_hspan_empty()\n");
}

// blend_solid_hspan_subpix_empty
void
blend_solid_hspan_empty_subpix(int x, int y, unsigned len,
						const color_type& c, const uint8* covers,
						agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_solid_hspan_empty_subpix()\n");
}

// blend_solid_vspan_empty
void
blend_solid_vspan_empty(int x, int y,
						unsigned len, const color_type& c,
						const uint8* covers,
						agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_solid_vspan_empty()\n");
}

// blend_color_hspan_empty
void
blend_color_hspan_empty(int x, int y, unsigned len,
						const color_type* colors,
						const uint8* covers, uint8 cover,
						agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_color_hspan_empty()\n");
}

// blend_color_vspan_empty
void
blend_color_vspan_empty(int x, int y, unsigned len,
						const color_type* colors,
						const uint8* covers, uint8 cover,
						agg_buffer* buffer, const PatternHandler* pattern)
{
	printf("blend_color_vspan_empty()\n");
}


/*!	Draws on a buffer whose alpha counts, as in a layer. The smooth edges must not
	become opaque there, or they would be mixed with the black of a transparent
	pixel. As everywhere, the alpha of the high and low color is ignored.
	\a Mode knows what color to draw at a pixel, if any.
*/
template<class Mode>
struct TransparentTarget {
	typedef PixelFormat::color_type color_type;
	typedef PixelFormat::agg_buffer agg_buffer;

	static void
	Blend(uint8* p, const rgb_color& color, uint8 cover)
	{
		cover = Mode::Cover(cover);
		if (cover == 255) {
			ASSIGN_OVER(p, color.red, color.green, color.blue);
		} else if (cover != 0) {
			BLEND_COMPOSITE(p, color.red, color.green, color.blue, cover);
		}
	}

	static void
	blend_pixel(int x, int y, const color_type& c, uint8 cover,
		agg_buffer* buffer, const PatternHandler* pattern)
	{
		rgb_color color;
		if (Mode::GetColor(pattern, pattern->IsHighColor(x, y), color))
			Blend(buffer->row_ptr(y) + (x << 2), color, cover);
	}

	static void
	blend_hline(int x, int y, unsigned len, const color_type& c, uint8 cover,
		agg_buffer* buffer, const PatternHandler* pattern)
	{
		for (; len > 0; len--)
			blend_pixel(x++, y, c, cover, buffer, pattern);
	}

	static void
	blend_solid_hspan(int x, int y, unsigned len, const color_type& c,
		const uint8* covers, agg_buffer* buffer, const PatternHandler* pattern)
	{
		for (; len > 0; len--)
			blend_pixel(x++, y, c, *covers++, buffer, pattern);
	}

	static void
	blend_solid_hspan_subpix(int x, int y, unsigned len, const color_type& c,
		const uint8* covers, agg_buffer* buffer, const PatternHandler* pattern)
	{
		// as in AggCompOpAdapter: alpha has no subpixels
		for (; len > 0; len -= 3, covers += 3) {
			blend_pixel(x++, y, c, (covers[0] + covers[1] + covers[2] + 2) / 3,
				buffer, pattern);
		}
	}

	static void
	blend_solid_vspan(int x, int y, unsigned len, const color_type& c,
		const uint8* covers, agg_buffer* buffer, const PatternHandler* pattern)
	{
		for (; len > 0; len--)
			blend_pixel(x, y++, c, *covers++, buffer, pattern);
	}

	static void
	blend_color_hspan(int x, int y, unsigned len, const color_type* colors,
		const uint8* covers, uint8 cover, agg_buffer* buffer,
		const PatternHandler* pattern)
	{
		uint8* p = buffer->row_ptr(y) + (x << 2);
		for (; len > 0; len--, colors++, p += 4) {
			rgb_color color = make_color(colors->r, colors->g, colors->b);
			if (Mode::GetSpanColor(pattern, colors->a, color))
				Blend(p, color, covers != NULL ? *covers : cover);
			if (covers != NULL)
				covers++;
		}
	}
};


struct CopyMode {
	static uint8 Cover(uint8 cover) { return cover; }

	static bool
	GetColor(const PatternHandler* pattern, bool high, rgb_color& color)
	{
		color = high ? pattern->HighColor() : pattern->LowColor();
		return true;
	}

	static bool
	GetSpanColor(const PatternHandler* pattern, uint8 alpha, rgb_color& color)
	{
		return true;
	}
};


struct OverMode : CopyMode {
	static bool
	GetColor(const PatternHandler* pattern, bool high, rgb_color& color)
	{
		color = pattern->HighColor();
		return high;
	}

	static bool
	GetSpanColor(const PatternHandler* pattern, uint8 alpha, rgb_color& color)
	{
		return alpha != 0;
	}
};


struct EraseMode : CopyMode {
	static bool
	GetColor(const PatternHandler* pattern, bool high, rgb_color& color)
	{
		color = pattern->LowColor();
		return high;
	}

	static bool
	GetSpanColor(const PatternHandler* pattern, uint8 alpha, rgb_color& color)
	{
		color = pattern->LowColor();
		return alpha != 0;
	}
};


//!	The average with what is below is the same as half of the opacity.
struct BlendMode : CopyMode {
	static uint8 Cover(uint8 cover) { return (cover + 1) / 2; }

	static bool
	GetSpanColor(const PatternHandler* pattern, uint8 alpha, rgb_color& color)
	{
		return alpha != 0;
	}
};


// #pragma mark -

// constructor
PixelFormat::PixelFormat(agg::rendering_buffer& rb,
						 const PatternHandler* handler)
	: fBuffer(&rb),
	  fPatternHandler(handler),
	  fTransparentTarget(false),

	  fBlendPixel(blend_pixel_empty),
	  fBlendHLine(blend_hline_empty),
	  fBlendVLine(blend_vline_empty),
	  fBlendSolidHSpan(blend_solid_hspan_empty),
	  fBlendSolidHSpanSubpix(blend_solid_hspan_empty_subpix),
	  fBlendSolidVSpan(blend_solid_vspan_empty),
	  fBlendColorHSpan(blend_color_hspan_empty),
	  fBlendColorVSpan(blend_color_vspan_empty)
{
}

// destructor
PixelFormat::~PixelFormat()
{
}

// SetDrawingMode
void
PixelFormat::SetDrawingMode(drawing_mode mode, source_alpha alphaSrcMode,
							alpha_function alphaFncMode)
{
	if (fTransparentTarget) {
		// The result of the other modes depends on what is below the layer, which
		// can't be expressed by a color and its alpha.
		switch (mode) {
			case B_OP_COPY:
				// The edges of other patterns are mixed with the low color.
				if (!fPatternHandler->IsSolid())
					break;
				SetAggCompOpAdapter<TransparentTarget<CopyMode> >();
				return;
			case B_OP_OVER:
				SetAggCompOpAdapter<TransparentTarget<OverMode> >();
				return;
			case B_OP_ERASE:
				SetAggCompOpAdapter<TransparentTarget<EraseMode> >();
				return;
			case B_OP_BLEND:
				SetAggCompOpAdapter<TransparentTarget<BlendMode> >();
				return;
			default:
				break;
		}
		// B_ALPHA_OVERLAY makes every pixel opaque.
		if (alphaFncMode == B_ALPHA_OVERLAY)
			alphaFncMode = B_ALPHA_COMPOSITE;
	}

	switch (mode) {
		// These drawing modes discard source pixels
		// which have the current low color.
		case B_OP_OVER:
			if (fPatternHandler->IsSolid()) {
				fBlendPixel = blend_pixel_over_solid;
				fBlendHLine = blend_hline_over_solid;
				fBlendSolidHSpan = blend_solid_hspan_over_solid;
				fBlendSolidVSpan = blend_solid_vspan_over_solid;
				fBlendSolidHSpanSubpix = blend_solid_hspan_over_solid_subpix;
			} else {
				fBlendPixel = blend_pixel_over;
				fBlendHLine = blend_hline_over;
				fBlendSolidHSpanSubpix = blend_solid_hspan_over_subpix;
				fBlendSolidHSpan = blend_solid_hspan_over;
				fBlendSolidVSpan = blend_solid_vspan_over;
			}
			fBlendColorHSpan = blend_color_hspan_over;
			break;
		case B_OP_ERASE:
			fBlendPixel = blend_pixel_erase;
			fBlendHLine = blend_hline_erase;
			fBlendSolidHSpanSubpix = blend_solid_hspan_erase_subpix;
			fBlendSolidHSpan = blend_solid_hspan_erase;
			fBlendSolidVSpan = blend_solid_vspan_erase;
			fBlendColorHSpan = blend_color_hspan_erase;
			break;
		case B_OP_INVERT:
			fBlendPixel = blend_pixel_invert;
			fBlendHLine = blend_hline_invert;
			fBlendSolidHSpanSubpix = blend_solid_hspan_invert_subpix;
			fBlendSolidHSpan = blend_solid_hspan_invert;
			fBlendSolidVSpan = blend_solid_vspan_invert;
			fBlendColorHSpan = blend_color_hspan_invert;
			break;
		case B_OP_SELECT:
			fBlendPixel = blend_pixel_select;
			fBlendHLine = blend_hline_select;
			fBlendSolidHSpanSubpix = blend_solid_hspan_select_subpix;
			fBlendSolidHSpan = blend_solid_hspan_select;
			fBlendSolidVSpan = blend_solid_vspan_select;
			fBlendColorHSpan = blend_color_hspan_select;
			break;

		// In these drawing modes, the current high
		// and low color are treated equally.
		case B_OP_COPY:
			if (fPatternHandler->IsSolid()) {
				fBlendPixel = blend_pixel_copy_solid;
				fBlendHLine = blend_hline_copy_solid;
				fBlendSolidHSpanSubpix = blend_solid_hspan_copy_solid_subpix;
				fBlendSolidHSpan = blend_solid_hspan_copy_solid;
				fBlendSolidVSpan = blend_solid_vspan_copy_solid;
				fBlendColorHSpan = blend_color_hspan_copy_solid;
			} else {
				fBlendPixel = blend_pixel_copy;
				fBlendHLine = blend_hline_copy;
				fBlendSolidHSpanSubpix = blend_solid_hspan_copy_subpix;
				fBlendSolidHSpan = blend_solid_hspan_copy;
				fBlendSolidVSpan = blend_solid_vspan_copy;
				fBlendColorHSpan = blend_color_hspan_copy;
			}
			break;
		case B_OP_ADD:
			fBlendPixel = blend_pixel_add;
			fBlendHLine = blend_hline_add;
			fBlendSolidHSpanSubpix = blend_solid_hspan_add_subpix;
			fBlendSolidHSpan = blend_solid_hspan_add;
			fBlendSolidVSpan = blend_solid_vspan_add;
			fBlendColorHSpan = blend_color_hspan_add;
			break;
		case B_OP_SUBTRACT:
			fBlendPixel = blend_pixel_subtract;
			fBlendHLine = blend_hline_subtract;
			fBlendSolidHSpanSubpix = blend_solid_hspan_subtract_subpix;
			fBlendSolidHSpan = blend_solid_hspan_subtract;
			fBlendSolidVSpan = blend_solid_vspan_subtract;
			fBlendColorHSpan = blend_color_hspan_subtract;
			break;
		case B_OP_BLEND:
			fBlendPixel = blend_pixel_blend;
			fBlendHLine = blend_hline_blend;
			fBlendSolidHSpanSubpix = blend_solid_hspan_blend_subpix;
			fBlendSolidHSpan = blend_solid_hspan_blend;
			fBlendSolidVSpan = blend_solid_vspan_blend;
			fBlendColorHSpan = blend_color_hspan_blend;
			break;
		case B_OP_MIN:
			fBlendPixel = blend_pixel_min;
			fBlendHLine = blend_hline_min;
			fBlendSolidHSpanSubpix = blend_solid_hspan_min_subpix;
			fBlendSolidHSpan = blend_solid_hspan_min;
			fBlendSolidVSpan = blend_solid_vspan_min;
			fBlendColorHSpan = blend_color_hspan_min;
			break;
		case B_OP_MAX:
			fBlendPixel = blend_pixel_max;
			fBlendHLine = blend_hline_max;
			fBlendSolidHSpanSubpix = blend_solid_hspan_max_subpix;
			fBlendSolidHSpan = blend_solid_hspan_max;
			fBlendSolidVSpan = blend_solid_vspan_max;
			fBlendColorHSpan = blend_color_hspan_max;
			break;

		// This drawing mode is the only one considering
		// alpha at all. In B_CONSTANT_ALPHA, the alpha
		// value from the current high color is used for
		// all computations. In B_PIXEL_ALPHA, the alpha
		// is considered at every source pixel.
		// To simplify the implementation, four separate
		// DrawingMode classes are used to cover the
		// four possible combinations of alpha enabled drawing.
		case B_OP_ALPHA:
			if (alphaSrcMode == B_CONSTANT_ALPHA) {
				if (alphaFncMode == B_ALPHA_OVERLAY) {
					if (fPatternHandler->IsSolid()) {
						fBlendPixel = blend_pixel_alpha_co_solid;
						fBlendHLine = blend_hline_alpha_co_solid;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_co_solid_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_co_solid;
						fBlendSolidVSpan = blend_solid_vspan_alpha_co_solid;
					} else {
						fBlendPixel = blend_pixel_alpha_co;
						fBlendHLine = blend_hline_alpha_co;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_co_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_co;
						fBlendSolidVSpan = blend_solid_vspan_alpha_co;
					}
					fBlendColorHSpan = blend_color_hspan_alpha_co;
				} else if (alphaFncMode == B_ALPHA_COMPOSITE) {
					fBlendPixel = blend_pixel_alpha_cc;
					fBlendHLine = blend_hline_alpha_cc;
					fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_cc_subpix;
					fBlendSolidHSpan = blend_solid_hspan_alpha_cc;
					fBlendSolidVSpan = blend_solid_vspan_alpha_cc;
					fBlendColorHSpan = blend_color_hspan_alpha_cc;
				}
			} else if (alphaSrcMode == B_PIXEL_ALPHA){
				if (alphaFncMode == B_ALPHA_OVERLAY) {
					if (fPatternHandler->IsSolid()) {
						fBlendPixel = blend_pixel_alpha_po_solid;
						fBlendHLine = blend_hline_alpha_po_solid;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_po_solid_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_po_solid;
						fBlendSolidVSpan = blend_solid_vspan_alpha_po_solid;
					} else {
						fBlendPixel = blend_pixel_alpha_po;
						fBlendHLine = blend_hline_alpha_po;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_po_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_po;
						fBlendSolidVSpan = blend_solid_vspan_alpha_po;
					}
					fBlendColorHSpan = blend_color_hspan_alpha_po;
				} else if (alphaFncMode == B_ALPHA_COMPOSITE) {
					if (fPatternHandler->IsSolid()) {
						fBlendPixel = blend_pixel_alpha_pc_solid;
						fBlendHLine = blend_hline_alpha_pc_solid;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_pc_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_pc_solid;
						fBlendSolidVSpan = blend_solid_vspan_alpha_pc_solid;
						fBlendColorHSpan = blend_color_hspan_alpha_pc_solid;
					} else {
						fBlendPixel = blend_pixel_alpha_pc;
						fBlendHLine = blend_hline_alpha_pc;
						fBlendSolidHSpanSubpix = blend_solid_hspan_alpha_pc_subpix;
						fBlendSolidHSpan = blend_solid_hspan_alpha_pc;
						fBlendSolidVSpan = blend_solid_vspan_alpha_pc;
						fBlendColorHSpan = blend_color_hspan_alpha_pc;
					}
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_SOURCE_IN) {
					SetAggCompOpAdapter<alpha_src_in>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_SOURCE_OUT) {
					SetAggCompOpAdapter<alpha_src_out>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_SOURCE_ATOP) {
					SetAggCompOpAdapter<alpha_src_atop>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DESTINATION_OVER) {
					SetAggCompOpAdapter<alpha_dst_over>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DESTINATION_IN) {
					SetAggCompOpAdapter<alpha_dst_in>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DESTINATION_OUT) {
					SetAggCompOpAdapter<alpha_dst_out>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DESTINATION_ATOP) {
					SetAggCompOpAdapter<alpha_dst_atop>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_XOR) {
					SetAggCompOpAdapter<alpha_xor>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_CLEAR) {
					SetAggCompOpAdapter<alpha_clear>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DIFFERENCE) {
					SetAggCompOpAdapter<alpha_difference>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_LIGHTEN) {
					SetAggCompOpAdapter<alpha_lighten>();
				} else if (alphaFncMode == B_ALPHA_COMPOSITE_DARKEN) {
					SetAggCompOpAdapter<alpha_darken>();
				}
			}
			break;

		default:
fprintf(stderr, "PixelFormat::SetDrawingMode() - drawing_mode not implemented\n");
//			return fDrawingModeBGRA32Copy;
			break;
	}
}
