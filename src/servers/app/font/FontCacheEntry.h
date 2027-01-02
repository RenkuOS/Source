/*
 * Copyright 2007-2009, Haiku. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Maxim Shemanarev <mcseemagg@yahoo.com>
 *		Stephan Aßmus <superstippi@gmx.de>
 *		Andrej Spielmann, <andrej.spielmann@seh.ox.ac.uk>
 */

//----------------------------------------------------------------------------
// Anti-Grain Geometry - Version 2.4
// Copyright (C) 2002-2005 Maxim Shemanarev (http://www.antigrain.com)
//
// Permission to copy, use, modify, sell and distribute this software
// is granted provided this copyright notice appears in all copies.
// This software is provided "as is" without express or implied
// warranty, and with no claim as to its suitability for any purpose.
//
//----------------------------------------------------------------------------
// Contact: mcseem@antigrain.com
//			mcseemagg@yahoo.com
//			http://www.antigrain.com
//----------------------------------------------------------------------------

#ifndef FONT_CACHE_ENTRY_H
#define FONT_CACHE_ENTRY_H


#include <new>

#include <AutoDeleter.h>
#include <Locker.h>

#include <agg_conv_curve.h>
#include <agg_conv_contour.h>
#include <agg_conv_transform.h>

#include "ServerFont.h"
#include "FontEngine.h"
#include "MultiLocker.h"
#include "Referenceable.h"
#include "Transformable.h"


/*!	What AGG's rasterizer makes of the outline of a glyph at one position within
	a pixel, so that it can be drawn again without the rasterizer.
*/
struct GlyphPicture {
	GlyphPicture(int32 key, uint32 dataSize)
		:
		key(key),
		data((uint8*)malloc(dataSize)),
		data_size(dataSize)
	{
	}

	~GlyphPicture()
	{
		free(data);
	}

	int32			key;
	uint8*			data;
		// serialized scanlines, like glyph_data_gray8 or glyph_data_subpix
	uint32			data_size;
	int32			origin_x;
	int32			origin_y;
		// where the origin of the glyph is in the scanlines
};


/*!	The pictures of one glyph. Add() needs the write lock of the
	FontCacheEntry, the others its read lock, and a picture may be gone once
	that is released.
*/
class GlyphPictures {
public:
								GlyphPictures();
								~GlyphPictures();

	/*!	\a x and \a y are in 1/256 pixel, the resolution of the rasterizer. */
	static	int32				KeyFor(int32 x, int32 y, bool subpixel)
									{ return 1 << 17 | (subpixel ? 1 : 0) << 16
										| (y & 0xff) << 8 | (x & 0xff); }

	//!	Not rounded to pixels like GlyphCache::bounds.
			void				SetOutlineBounds(const agg::rect_d& bounds)
									{ fOutlineBounds = bounds; }
			const agg::rect_d&	OutlineBounds() const
									{ return fOutlineBounds; }

			const GlyphPicture*	Find(int32 key) const;
			bool				WasMissed(int32 key) const;
			void				SetMissed(int32 key);
			void				Add(GlyphPicture* picture);

	static	int32				TotalBytes()
									{ return atomic_get(&sTotalBytes); }

	static	const int32			kMaxTotalBytes
									= (sizeof(void*) > 4 ? 16 : 4) << 20;

private:
								GlyphPictures(const GlyphPictures&);
			GlyphPictures&		operator=(const GlyphPictures&);

	static	int32				_BytesOf(const GlyphPicture* picture)
									{ return sizeof(GlyphPicture)
										+ picture->data_size; }

	static	const int32			kCount = 8;

			agg::rect_d			fOutlineBounds;
			GlyphPicture*		fPictures[kCount];
			int32				fNextPicture;
			int32				fMissedKeys[kCount];
			int32				fNextMissedKey;

	static	int32				sTotalBytes;
};


struct GlyphCache {
	GlyphCache(uint32 glyphIndex, uint32 dataSize, glyph_data_type dataType,
			const agg::rect_i& bounds, float advanceX, float advanceY,
			float preciseAdvanceX, float preciseAdvanceY,
			float insetLeft, float insetRight)
		:
		glyph_index(glyphIndex),
		data((uint8*)malloc(dataSize)),
		data_size(dataSize),
		data_type(dataType),
		bounds(bounds),
		advance_x(advanceX),
		advance_y(advanceY),
		precise_advance_x(preciseAdvanceX),
		precise_advance_y(preciseAdvanceY),
		inset_left(insetLeft),
		inset_right(insetRight),
		pictures(dataType == glyph_data_outline
			? new(std::nothrow) GlyphPictures() : NULL),
		hash_link(NULL)
	{
	}

	~GlyphCache()
	{
		delete pictures;
		free(data);
	}

	uint32			glyph_index;
	uint8*			data;
	uint32			data_size;
	glyph_data_type	data_type;
	agg::rect_i		bounds;
	float			advance_x;
	float			advance_y;
	float			precise_advance_x;
	float			precise_advance_y;
	float			inset_left;
	float			inset_right;
	GlyphPictures*	pictures;
		// only for an outline, and may be NULL even then

	GlyphCache*		hash_link;
};

class FontCache;

class FontCacheEntry : public MultiLocker, public BReferenceable {
 public:
	typedef FontEngine::PathAdapter					GlyphPathAdapter;
	typedef FontEngine::Gray8Adapter				GlyphGray8Adapter;
	typedef GlyphGray8Adapter::embedded_scanline	GlyphGray8Scanline;
	typedef FontEngine::MonoAdapter					GlyphMonoAdapter;
	typedef GlyphMonoAdapter::embedded_scanline		GlyphMonoScanline;
	typedef FontEngine::SubpixAdapter				SubpixAdapter;
	typedef agg::conv_curve<GlyphPathAdapter>		CurveConverter;
	typedef agg::conv_contour<CurveConverter>		ContourConverter;

	typedef agg::conv_transform<CurveConverter, Transformable>
													TransformedOutline;

	typedef agg::conv_transform<ContourConverter, Transformable>
													TransformedContourOutline;


								FontCacheEntry();
	virtual						~FontCacheEntry();

			bool				Init(const ServerFont& font, bool forceVector);

			bool				HasGlyphs(const char* utf8String,
									ssize_t glyphCount) const;

			const GlyphCache*	CachedGlyph(uint32 glyphCode);
			const GlyphCache*	CreateGlyph(uint32 glyphCode,
									FontCacheEntry* fallbackEntry = NULL);
			bool				CanCreateGlyph(uint32 glyphCode);

			void				InitAdaptors(const GlyphCache* glyph,
									double x, double y,
									GlyphMonoAdapter& monoAdapter,
									GlyphGray8Adapter& gray8Adapter,
									GlyphPathAdapter& pathAdapter,
									double scale = 1.0);

			bool				GetKerning(uint32 glyphCode1,
									uint32 glyphCode2, double* x, double* y);

	static	void				GenerateSignature(char* signature,
									size_t signatureSize,
									const ServerFont& font, bool forceVector);

	// private to FontCache class:
			int64				StyleUniqueID() const
									{ return fStyleUniqueID; }
			void				UpdateUsage();
			bigtime_t			LastUsed() const
									{ return fLastUsedTime; }
			uint64				UsedCount() const
									{ return fUseCounter; }

 private:
								FontCacheEntry(const FontCacheEntry&);
			const FontCacheEntry& operator=(const FontCacheEntry&);

	static	glyph_rendering		_RenderTypeFor(const ServerFont& font,
									bool forceVector);

			class GlyphCachePool;

			ObjectDeleter<GlyphCachePool>
								fGlyphCache;
			FontEngine			fEngine;
			int64				fStyleUniqueID;

	static	BLocker				sUsageUpdateLock;
			bigtime_t			fLastUsedTime;
			uint64				fUseCounter;
};

#endif // FONT_CACHE_ENTRY_H

