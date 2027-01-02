/*
 * Copyright 2005-2009, Stephan Aßmus <superstippi@gmx.de>.
 * Copyright 2008, Andrej Spielmann <andrej.spielmann@seh.ox.ac.uk>.
 * All rights reserved. Distributed under the terms of the MIT License.
 */

#include "AGGTextRenderer.h"

#include <agg_basics.h>
#include <agg_bounding_rect.h>
#include <agg_conv_segmentator.h>
#include <agg_conv_stroke.h>
#include <agg_conv_transform.h>
#include <agg_path_storage.h>
#include <agg_scanline_boolean_algebra.h>
#include <agg_trans_affine.h>

#include <math.h>
#include <string.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#define SHOW_GLYPH_BOUNDS 0

#include "GlobalSubpixelSettings.h"
#include "GlyphLayoutEngine.h"
#include "IntRect.h"


AGGTextRenderer::AGGTextRenderer(renderer_base& baseRenderer,
		renderer_subpix_type& subpixRenderer,
		renderer_type& solidRenderer, renderer_bin_type& binRenderer,
		scanline_unpacked_type& scanline,
		scanline_unpacked_subpix_type& subpixScanline,
		rasterizer_subpix_type& subpixRasterizer,
		scanline_unpacked_masked_type*& maskedScanline,
		agg::trans_affine& viewTransformation)
	:
	fPathAdaptor(),
	fGray8Adaptor(),
	fGray8Scanline(),
	fMonoAdaptor(),
	fMonoScanline(),

	fCurves(fPathAdaptor),
	fContour(fCurves),

	fBaseRenderer(baseRenderer),
	fSolidRenderer(solidRenderer),
	fBinRenderer(binRenderer),
	fSubpixRenderer(subpixRenderer),
	fScanline(scanline),
	fSubpixScanline(subpixScanline),
	fSubpixRasterizer(subpixRasterizer),
	fMaskedScanline(maskedScanline),

	fRasterizer(),

	fHinted(true),
	fAntialias(true),
	fEmbeddedTransformation(),
	fViewTransformation(viewTransformation)
{
	fCurves.approximation_scale(2.0);
	fContour.auto_detect_orientation(false);
}


AGGTextRenderer::~AGGTextRenderer()
{
}


void
AGGTextRenderer::SetFont(const ServerFont& font)
{
	fFont = font;

	// construct an embedded transformation (rotate & shear)
	fEmbeddedTransformation.Reset();
	fEmbeddedTransformation.ShearBy(B_ORIGIN,
		(90.0 - font.Shear()) * M_PI / 180.0, 0.0);
	fEmbeddedTransformation.RotateBy(B_ORIGIN,
		-font.Rotation() * M_PI / 180.0);

	fContour.width(font.FalseBoldWidth() * 2.0);
}


void
AGGTextRenderer::SetHinting(bool hinting)
{
	fHinted = hinting;
}


void
AGGTextRenderer::SetAntialiasing(bool antialiasing)
{
	if (fAntialias != antialiasing) {
		fAntialias = antialiasing;
		// NOTE: The fSubpixRasterizer is not used when anti-aliasing is
		// disabled.
		if (!fAntialias)
			fRasterizer.gamma(agg::gamma_threshold(0.5));
		else
			fRasterizer.gamma(agg::gamma_power(1.0));
	}
}


typedef agg::conv_transform<FontCacheEntry::CurveConverter, Transformable>
	conv_font_trans_type;

typedef agg::conv_transform<FontCacheEntry::ContourConverter, Transformable>
	conv_font_contour_trans_type;



// Bigger glyphs are always drawn from their outlines, as their pictures would
// need too much memory.
static const float kMaxPictureFontSize = 96;


/*!	Makes the picture of what is in \a rasterizer: an outline whose origin is in
	the pixel \a originX, \a originY. Returns NULL if there is not enough memory
	or nothing to see.
*/
template<class Rasterizer, class Scanline, class Storage>
static GlyphPicture*
make_glyph_picture(Rasterizer& rasterizer, Scanline& scanline, Storage& storage,
	int32 key, int32 originX, int32 originY)
{
	agg::render_scanlines(rasterizer, scanline, storage);
	if (storage.min_x() > storage.max_x())
		return NULL;

	GlyphPicture* picture
		= new(std::nothrow) GlyphPicture(key, storage.byte_size());
	if (picture == NULL || picture->data == NULL) {
		delete picture;
		return NULL;
	}

	storage.serialize(picture->data);
	picture->origin_x = originX;
	picture->origin_y = originY;
	return picture;
}


/*!	Draws a string glyph by glyph.

	The outlines of glyphs that touch each other go through the rasterizer
	together, so that they are blended as one shape. A glyph that touches no
	other one is drawn alone. As the next glyph may touch it, this happens one
	glyph later (fPending).

	A glyph that is drawn alone looks exactly the same from its GlyphPicture and
	from its outline, so text doesn't change when it is drawn again. Therefore,
	it must not depend on the pictures which glyphs are drawn alone, and the
	outline is drawn at the position the picture is for, in 1/256 pixel.
	Moving it by whole pixels then changes nothing, as neither the curves nor
	the rasterizer round anything differently, except for negative coordinates.
*/
class AGGTextRenderer::StringRenderer {
public:
	StringRenderer(const IntRect& clippingFrame, bool dryRun,
			FontCacheEntry::TransformedOutline& transformedGlyph,
			FontCacheEntry::TransformedContourOutline& transformedContour,
			const Transformable& transform,
			const BPoint& transformOffset,
			BPoint* nextCharPos,
			AGGTextRenderer& renderer,
			FontCacheReference& cacheReference)
		:
		fTransform(transform),
		fTransformOffset(transformOffset),
		fClippingFrame(clippingFrame),
		fDryRun(dryRun),
		fVector(false),
		fBounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN),
		fNextCharPos(nextCharPos),
		fPlacedBounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN),
		fMissingCount(0),

		fTransformedGlyph(transformedGlyph),
		fTransformedContour(transformedContour),

		fRenderer(renderer),
		fCacheReference(cacheReference)
	{
		fSubpixelAntiAliased = gSubpixelAntialiasing && fRenderer.Antialiasing();
		fUsePictures = fTransform.IsTranslationOnly()
			&& fRenderer.Antialiasing() && fRenderer.fContour.width() == 0.0
			&& fRenderer.fFont.Size() <= kMaxPictureFontSize;
		fPending.glyph = NULL;
	}

	bool NeedsVector()
	{
		return !fTransform.IsTranslationOnly()
			|| (fSubpixelAntiAliased && fRenderer.fMaskedScanline != NULL);
	}

	void Start()
	{
		fRenderer.fRasterizer.reset();
		fRenderer.fSubpixRasterizer.reset();
	}

	void Finish(double x, double y)
	{
		_DrawPending();

		if (fVector) {
			if (fRenderer.fMaskedScanline != NULL) {
				agg::render_scanlines(fRenderer.fRasterizer,
					*fRenderer.fMaskedScanline, fRenderer.fSolidRenderer);
			} else if (fSubpixelAntiAliased) {
				agg::render_scanlines(fRenderer.fSubpixRasterizer,
					fRenderer.fSubpixScanline, fRenderer.fSubpixRenderer);
			} else {
				agg::render_scanlines(fRenderer.fRasterizer,
					fRenderer.fScanline, fRenderer.fSolidRenderer);
			}
		}

		if (!fDryRun) {
			if ((fRenderer.fFont.Face() & B_UNDERSCORE_FACE) != 0)
				_DrawHorizontalLine(y + 2);

			if ((fRenderer.fFont.Face() & B_STRIKEOUT_FACE) != 0) {
				font_height fontHeight;
				fRenderer.fFont.GetHeight(fontHeight);
				_DrawHorizontalLine(y - (fontHeight.ascent + fontHeight.descent) / 4);
			}
		}

		if (fNextCharPos) {
			fNextCharPos->x = x;
			fNextCharPos->y = y;
			fTransform.Transform(fNextCharPos);
		}

		_MakeMissingPictures();
	}

	void ConsumeEmptyGlyph(int32 index, uint32 charCode, double x, double y)
	{
	}

	void _RenderColorGlyph(const GlyphCache* glyph, double x, double y)
	{
		// A colour bitmap (emoji) keeps its own colours: its alpha is the
		// coverage, so it is drawn through the clipping region with the
		// view's drawing mode, like antialiased text. It is not rotated or
		// sheared, and an alpha mask (ClipToPicture()) does not apply.
		// TODO: Apply the alpha mask (fRenderer.fMaskedScanline).
		int32 dimensions[2];
		if (glyph->data_size < sizeof(dimensions))
			return;
		memcpy(dimensions, glyph->data, sizeof(dimensions));
		int32 width = dimensions[0];
		int32 height = dimensions[1];
		if (width <= 0 || height <= 0 || glyph->data_size
				< sizeof(dimensions) + (uint32)width * height * 4) {
			return;
		}
		const uint8* pixels = glyph->data + sizeof(dimensions);

		int left = agg::iround(x) + glyph->bounds.x1;
		int top = agg::iround(y) + glyph->bounds.y1;

		enum { kSpan = 64 };
		pixfmt::color_type colors[kSpan];
		uint8 covers[kSpan];
		renderer_base& base = fRenderer.fBaseRenderer;
		for (int32 row = 0; row < height; row++) {
			const uint8* p = pixels + row * width * 4;
			for (int32 start = 0; start < width; start += kSpan) {
				int32 count = width - start < kSpan ? width - start : kSpan;
				for (int32 i = 0; i < count; i++, p += 4) {
					colors[i] = pixfmt::color_type(p[0], p[1], p[2], 255);
					covers[i] = p[3];
				}
				base.blend_color_hspan(left + start, top + row, count,
					colors, covers);
			}
		}
	}

	bool ConsumeGlyph(int32 index, uint32 charCode, const GlyphCache* glyph,
		FontCacheEntry* entry, double x, double y, double advanceX,
			double advanceY)
	{
		// "glyphBounds" is the bounds of the glyph transformed
		// by the x y location of the glyph along the base line,
		// it is therefore yet "untransformed" in case there is an
		// embedded transformation.
		const agg::rect_i& r = glyph->bounds;
		if (!r.is_valid())
			return true;
		IntRect glyphBounds(int32(r.x1 + x), int32(r.y1 + y - 1),
			int32(r.x2 + x + 1), int32(r.y2 + y + 1));
			// NOTE: "-1"/"+1" converts the glyph bounding box from pixel
			// indices to pixel area coordinates

		// track bounding box
		fBounds = fBounds | glyphBounds;

		// render the glyph if this is not a dry run
		if (!fDryRun) {
			// init the fontmanager's embedded adaptors
			// NOTE: The initialization for the "location" of
			// the glyph is different depending on whether we
			// deal with non-(rotated/sheared) text, in which
			// case we have a native FT bitmap. For rotated or
			// sheared text, we use AGG vector outlines and
			// a transformation pipeline, which will be applied
			// _after_ we retrieve the outline, and that's why
			// we simply pass x and y, which are untransformed.

			// "glyphBounds" is now transformed into screen coords
			// in order to stop drawing when we are already outside
			// of the clipping frame
			double transformedX = x;
			double transformedY = y;
			if (glyph->data_type != glyph_data_outline) {
				// we cannot use the transformation pipeline
				transformedX = x + fTransformOffset.x;
				transformedY = y + fTransformOffset.y;
				entry->InitAdaptors(glyph, transformedX, transformedY,
					fRenderer.fMonoAdaptor,
					fRenderer.fGray8Adaptor,
					fRenderer.fPathAdaptor);

				glyphBounds.OffsetBy(fTransformOffset);
			} else {
				entry->InitAdaptors(glyph, x, y,
					fRenderer.fMonoAdaptor,
					fRenderer.fGray8Adaptor,
					fRenderer.fPathAdaptor);

				int32 falseBoldWidth = (int32)fRenderer.fContour.width();
				if (falseBoldWidth != 0)
					glyphBounds.InsetBy(-falseBoldWidth, -falseBoldWidth);
				// TODO: not correct! this is later used for clipping,
				// but it doesn't get the rect right
				glyphBounds = fTransform.TransformBounds(glyphBounds);
			}

			if (fClippingFrame.Intersects(glyphBounds)) {
				switch (glyph->data_type) {
					case glyph_data_mono:
						agg::render_scanlines(fRenderer.fMonoAdaptor,
							fRenderer.fMonoScanline, fRenderer.fBinRenderer);
						break;

					case glyph_data_gray8:
						if (fRenderer.fMaskedScanline != NULL) {
							agg::render_scanlines(fRenderer.fGray8Adaptor,
								*fRenderer.fMaskedScanline,
								fRenderer.fSolidRenderer);
						} else {
							agg::render_scanlines(fRenderer.fGray8Adaptor,
								fRenderer.fGray8Scanline,
								fRenderer.fSolidRenderer);
						}
						break;

					case glyph_data_bgra:
						_RenderColorGlyph(glyph, transformedX, transformedY);
						break;

					case glyph_data_subpix:
						// TODO: Handle alpha mask (fRenderer.fMaskedScanline)
						//       and remove the grayscale workaround for that.
						agg::render_scanlines(fRenderer.fGray8Adaptor,
							fRenderer.fGray8Scanline,
							fRenderer.fSubpixRenderer);
						break;

					case glyph_data_outline: {
						if (fUsePictures)
							_PlaceGlyph(glyph, x, y);
						else
							_AddOutline(glyph, x, y);
#if SHOW_GLYPH_BOUNDS
	agg::path_storage p;
	p.move_to(glyphBounds.left + 0.5, glyphBounds.top + 0.5);
	p.line_to(glyphBounds.right + 0.5, glyphBounds.top + 0.5);
	p.line_to(glyphBounds.right + 0.5, glyphBounds.bottom + 0.5);
	p.line_to(glyphBounds.left + 0.5, glyphBounds.bottom + 0.5);
	p.close_polygon();
	agg::conv_stroke<agg::path_storage> ps(p);
	ps.width(1.0);
	if (fSubpixelAntiAliased && fRenderer.fMaskedScanline != NULL)
		fRenderer.fSubpixRasterizer.add_path(ps);
	else
		fRenderer.fRasterizer.add_path(ps);
#endif

						break;
					}
					default:
						break;
				}
			}
		}
		return true;
	}

	IntRect Bounds() const
	{
		return fBounds;
	}

private:
	struct PlacedGlyph {
		const GlyphCache*	glyph;
		int32				key;
		int32				left;
		int32				top;
		IntRect				bounds;
	};

	struct MissingPicture {
		const GlyphCache*	glyph;
		int32				key;
		bool				again;
	};

	bool _UsesSubpixels() const
	{
		return fSubpixelAntiAliased && fRenderer.fMaskedScanline == NULL;
	}

	void _AddOutline(const GlyphCache* glyph, double x, double y)
	{
		fVector = true;
		fRenderer.fPathAdaptor.init(glyph->data, glyph->data_size, x, y);
		if (_UsesSubpixels()) {
			if (fRenderer.fContour.width() == 0.0)
				fRenderer.fSubpixRasterizer.add_path(fTransformedGlyph);
			else
				fRenderer.fSubpixRasterizer.add_path(fTransformedContour);
		} else {
			if (fRenderer.fContour.width() == 0.0)
				fRenderer.fRasterizer.add_path(fTransformedGlyph);
			else
				fRenderer.fRasterizer.add_path(fTransformedContour);
		}
	}

	/*!	Adds the outline with its origin in the pixel \a left, \a top, at the
		position within it that is in \a key.
	*/
	template<class Rasterizer>
	void _AddOutline(Rasterizer& rasterizer, const GlyphCache* glyph, int32 key,
		int32 left, int32 top)
	{
		fRenderer.fPathAdaptor.init(glyph->data, glyph->data_size,
			left + (key & 0xff) / 256.0, top + ((key >> 8) & 0xff) / 256.0);
		rasterizer.add_path(fRenderer.fCurves);
	}

	void _AddOutline(const PlacedGlyph& placed)
	{
		fVector = true;
		if (_UsesSubpixels()) {
			_AddOutline(fRenderer.fSubpixRasterizer, placed.glyph, placed.key,
				placed.left, placed.top);
		} else {
			_AddOutline(fRenderer.fRasterizer, placed.glyph, placed.key,
				placed.left, placed.top);
		}
	}

	//!	Decides whether the glyph, and the one before it, are drawn alone.
	void _PlaceGlyph(const GlyphCache* glyph, double x, double y)
	{
		double deviceX = x;
		double deviceY = y;
		fTransform.Transform(&deviceX, &deviceY);
		const int32 fixedX = (int32)floor(deviceX * 256 + 0.5);
		const int32 fixedY = (int32)floor(deviceY * 256 + 0.5);

		PlacedGlyph placed;
		placed.glyph = glyph;
		placed.key = GlyphPictures::KeyFor(fixedX, fixedY, _UsesSubpixels());
		placed.left = fixedX >> 8;
		placed.top = fixedY >> 8;

		// the pixels that are covered
		agg::rect_d r(glyph->bounds.x1, glyph->bounds.y1, glyph->bounds.x2,
			glyph->bounds.y2);
		if (glyph->pictures != NULL)
			r = glyph->pictures->OutlineBounds();
		placed.bounds = IntRect((int32)floor(fixedX / 256.0 + r.x1),
			(int32)floor(fixedY / 256.0 + r.y1),
			(int32)ceil(fixedX / 256.0 + r.x2) - 1,
			(int32)ceil(fixedY / 256.0 + r.y2) - 1);

		const bool touches = fPlacedBounds.Intersects(placed.bounds);
		if (touches && fPending.glyph != NULL
			&& fPending.bounds.Intersects(placed.bounds)) {
			_AddOutline(fPending);
			fPending.glyph = NULL;
		}
		_DrawPending();

		fPlacedBounds = fPlacedBounds | placed.bounds;
		if (touches)
			_AddOutline(placed);
		else
			fPending = placed;
	}

	void _DrawPending()
	{
		if (fPending.glyph == NULL)
			return;

		const PlacedGlyph placed = fPending;
		fPending.glyph = NULL;

		GlyphPictures* pictures = placed.glyph->pictures;
		if (pictures != NULL) {
			const GlyphPicture* picture = pictures->Find(placed.key);
			if (picture != NULL) {
				_DrawPicture(picture, placed);
				return;
			}
			if (fMissingCount < kMaxMissing) {
				MissingPicture& missing = fMissing[fMissingCount++];
				missing.glyph = placed.glyph;
				missing.key = placed.key;
				missing.again = pictures->WasMissed(placed.key);
			}
		}

		if (placed.bounds.left < 0 || placed.bounds.top < 0) {
			// Only a picture looks the same as one here.
			GlyphPicture* picture = _MakePicture(placed.glyph, placed.key);
			if (picture != NULL)
				_DrawPicture(picture, placed);
			delete picture;
		} else if (_UsesSubpixels()) {
			fRenderer.fGlyphSubpixRasterizer.reset();
			_AddOutline(fRenderer.fGlyphSubpixRasterizer, placed.glyph,
				placed.key, placed.left, placed.top);
			agg::render_scanlines(fRenderer.fGlyphSubpixRasterizer,
				fRenderer.fSubpixScanline, fRenderer.fSubpixRenderer);
		} else {
			fRenderer.fGlyphRasterizer.reset();
			_AddOutline(fRenderer.fGlyphRasterizer, placed.glyph, placed.key,
				placed.left, placed.top);
			if (fRenderer.fMaskedScanline != NULL) {
				agg::render_scanlines(fRenderer.fGlyphRasterizer,
					*fRenderer.fMaskedScanline, fRenderer.fSolidRenderer);
			} else {
				agg::render_scanlines(fRenderer.fGlyphRasterizer,
					fRenderer.fScanline, fRenderer.fSolidRenderer);
			}
		}
	}

	void _DrawPicture(const GlyphPicture* picture, const PlacedGlyph& placed)
	{
		fRenderer.fGray8Adaptor.init(picture->data, picture->data_size,
			placed.left - picture->origin_x, placed.top - picture->origin_y);
		if (fRenderer.fMaskedScanline != NULL) {
			agg::render_scanlines(fRenderer.fGray8Adaptor,
				*fRenderer.fMaskedScanline, fRenderer.fSolidRenderer);
		} else if (fSubpixelAntiAliased) {
			agg::render_scanlines(fRenderer.fGray8Adaptor,
				fRenderer.fGray8Scanline, fRenderer.fSubpixRenderer);
		} else {
			agg::render_scanlines(fRenderer.fGray8Adaptor,
				fRenderer.fGray8Scanline, fRenderer.fSolidRenderer);
		}
	}

	/*!	Returns NULL if there is not enough memory or nothing to see. */
	GlyphPicture* _MakePicture(const GlyphCache* glyph, int32 key)
	{
		// The subpixel rasterizer can't handle negative coordinates, and
		// they are rounded differently.
		const int32 originX = 2 - glyph->bounds.x1;
		const int32 originY = 2 - glyph->bounds.y1;

		if (_UsesSubpixels()) {
			fRenderer.fGlyphSubpixRasterizer.reset();
			_AddOutline(fRenderer.fGlyphSubpixRasterizer, glyph, key, originX,
				originY);
			FontEngine::ScanlineStorageSubpix storage;
			return make_glyph_picture(fRenderer.fGlyphSubpixRasterizer,
				fRenderer.fSubpixScanline, storage, key, originX, originY);
		}

		fRenderer.fGlyphRasterizer.reset();
		_AddOutline(fRenderer.fGlyphRasterizer, glyph, key, originX, originY);
		FontEngine::ScanlineStorageAA storage;
		return make_glyph_picture(fRenderer.fGlyphRasterizer,
			fRenderer.fScanline, storage, key, originX, originY);
	}

	/*!	Makes the pictures that were missing not only this time, for the next
		time. This comes last, as it needs the write lock.
	*/
	void _MakeMissingPictures()
	{
		// The margin is there to not make pictures that Add() has to drop.
		if (GlyphPictures::TotalBytes()
				> GlyphPictures::kMaxTotalBytes - 128 * 1024) {
			return;
		}

		bool makeAny = false;
		for (int32 i = 0; i < fMissingCount; i++) {
			if (fMissing[i].again)
				makeAny = true;
			else
				fMissing[i].glyph->pictures->SetMissed(fMissing[i].key);
		}
		if (!makeAny || !fCacheReference.WriteLock())
			return;

		for (int32 i = 0; i < fMissingCount; i++) {
			const GlyphCache* glyph = fMissing[i].glyph;
			const int32 key = fMissing[i].key;
			if (!fMissing[i].again || glyph->pictures->Find(key) != NULL)
				continue;

			GlyphPicture* picture = _MakePicture(glyph, key);
			if (picture != NULL)
				glyph->pictures->Add(picture);
		}
	}

	void _DrawHorizontalLine(float y)
	{
		agg::path_storage path;
		IntRect bounds = fBounds;
		BPoint left(bounds.left, y);
		BPoint right(bounds.right, y);
		fTransform.Transform(&left);
		fTransform.Transform(&right);
		path.move_to(left.x + 0.5, left.y + 0.5);
		path.line_to(right.x + 0.5, right.y + 0.5);
		agg::conv_stroke<agg::path_storage> pathStorage(path);
		pathStorage.width(fRenderer.fFont.Size() / 12.0f);
		if (fRenderer.fMaskedScanline != NULL) {
			fRenderer.fRasterizer.add_path(pathStorage);
			agg::render_scanlines(fRenderer.fRasterizer,
				*fRenderer.fMaskedScanline, fRenderer.fSolidRenderer);
		} else if (fSubpixelAntiAliased) {
			fRenderer.fSubpixRasterizer.add_path(pathStorage);
			agg::render_scanlines(fRenderer.fSubpixRasterizer,
				fRenderer.fSubpixScanline, fRenderer.fSubpixRenderer);
		} else {
			fRenderer.fRasterizer.add_path(pathStorage);
			agg::render_scanlines(fRenderer.fRasterizer,
				fRenderer.fScanline, fRenderer.fSolidRenderer);
		}
	}

private:
	const Transformable& fTransform;
	const BPoint&		fTransformOffset;
	const IntRect&		fClippingFrame;
	bool				fDryRun;
	bool				fSubpixelAntiAliased;
	bool				fVector;
	IntRect				fBounds;
	BPoint*				fNextCharPos;

	enum { kMaxMissing = 32 };

	bool				fUsePictures;
	PlacedGlyph			fPending;
	IntRect				fPlacedBounds;
		// of all glyphs so far
	MissingPicture		fMissing[kMaxMissing];
	int32				fMissingCount;

	FontCacheEntry::TransformedOutline& fTransformedGlyph;
	FontCacheEntry::TransformedContourOutline& fTransformedContour;
	AGGTextRenderer&	fRenderer;
	FontCacheReference&	fCacheReference;
};


BRect
AGGTextRenderer::RenderString(const char* string, uint32 length,
	const BPoint& baseLine, const BRect& clippingFrame, bool dryRun,
	BPoint* nextCharPos, const escapement_delta* delta,
	FontCacheReference* cacheReference)
{
//printf("RenderString(\"%s\", length: %ld, dry: %d)\n", string, length, dryRun);

	Transformable transform(fEmbeddedTransformation);
	transform.TranslateBy(baseLine);
	transform *= fViewTransformation;

	fCurves.approximation_scale(transform.scale());

	// use a transformation behind the curves
	// (only if glyph->data_type == agg::glyph_data_outline)
	// in the pipeline for the rasterizer
	FontCacheEntry::TransformedOutline
		transformedOutline(fCurves, transform);
	FontCacheEntry::TransformedContourOutline
		transformedContourOutline(fContour, transform);

	// for when we bypass the transformation pipeline
	BPoint transformOffset(0.0, 0.0);
	transform.Transform(&transformOffset);
	IntRect clippingIntFrame(clippingFrame);

	FontCacheReference localReference;
	if (cacheReference == NULL)
		cacheReference = &localReference;

	StringRenderer renderer(clippingIntFrame, dryRun, transformedOutline, transformedContourOutline,
		transform, transformOffset, nextCharPos, *this, *cacheReference);

	GlyphLayoutEngine::LayoutGlyphs(renderer, fFont, string, length, INT32_MAX,
		delta, fFont.Spacing(), NULL, cacheReference);

	return transform.TransformBounds(renderer.Bounds());
}


BRect
AGGTextRenderer::RenderString(const char* string, uint32 length,
	const BPoint* offsets, const BRect& clippingFrame, bool dryRun,
	BPoint* nextCharPos, FontCacheReference* cacheReference)
{
//printf("RenderString(\"%s\", length: %ld, dry: %d)\n", string, length, dryRun);

	Transformable transform(fEmbeddedTransformation);
	transform *= fViewTransformation;

	fCurves.approximation_scale(transform.scale());

	// use a transformation behind the curves
	// (only if glyph->data_type == agg::glyph_data_outline)
	// in the pipeline for the rasterizer
	FontCacheEntry::TransformedOutline
		transformedOutline(fCurves, transform);
	FontCacheEntry::TransformedContourOutline
		transformedContourOutline(fContour, transform);

	// for when we bypass the transformation pipeline
	BPoint transformOffset(0.0, 0.0);
	transform.Transform(&transformOffset);
	IntRect clippingIntFrame(clippingFrame);

	FontCacheReference localReference;
	if (cacheReference == NULL)
		cacheReference = &localReference;

	StringRenderer renderer(clippingIntFrame, dryRun, transformedOutline, transformedContourOutline,
		transform, transformOffset, nextCharPos, *this, *cacheReference);

	GlyphLayoutEngine::LayoutGlyphs(renderer, fFont, string, length, INT32_MAX,
		NULL, fFont.Spacing(), offsets, cacheReference);

	return transform.TransformBounds(renderer.Bounds());
}
