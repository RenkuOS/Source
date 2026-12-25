/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef WINDOW_SHAPE_H
#define WINDOW_SHAPE_H


#include <vector>

#include <Rect.h>
#include <Region.h>

#include "Decorator.h"


/*!	What the compositor needs to know about the outline of a window: which of
	its pixels hide what is behind them, which ones are blended with it, and
	where its shadow falls.
*/
class WindowShape {
public:
			enum corner_kind {
				LEFT_TOP,
				RIGHT_TOP,
				LEFT_BOTTOM,
				RIGHT_BOTTOM
			};

			struct Corner {
				BRect			frame;
				int32			radius;
				corner_kind		kind;
			};

								WindowShape();

			// Returns false if there was nothing to do.
			bool				SetTo(
									const std::vector<Decorator::ShapeRect>& shape,
									const BRegion& fullRegion, bool hasShadow,
									bool isGlow, rgb_color glowColor);

			const BRegion&		OpaqueRegion() const { return fOpaqueRegion; }
			const BRegion&		EdgeRegion() const { return fEdgeRegion; }
			const std::vector<Corner>&
								Corners() const { return fCorners; }

			bool				HasShadow() const { return fHasShadow; }
			bool				IsGlow() const { return fIsGlow; }
			rgb_color			GlowColor() const { return fGlowColor; }
			const std::vector<BRect>&
								ShadowRects() const { return fShadowRects; }
			const BRect&		ShadowFrame() const { return fShadowFrame; }

			// Everything the window has an effect on.
			const BRect&		Bounds() const { return fBounds; }

			// Whether a point of the window counts as part of it. Less than
			// half of a pixel that is cut off doesn't.
			bool				Contains(const BPoint& where) const;

	// The share of each pixel of a corner that belongs to the window, 0 - 255.
	// The radius * radius pixels are for the left top corner.
	static	const uint8*		CoverageFor(int32 radius);

	// How dark the shadow of one edge is, from the outside of the shadow to
	// the inside, in 2 * ShadowMargin() + 1 steps.
	static	const uint8*		ShadowProfile();
	// The same along a corner of the given radius, by the distance from its
	// centre: \a size rows of \a size pixels. There is no shadow beyond.
	static	const uint8*		ShadowCurveFor(int32 radius, int32& size);
	static	int32				ShadowMargin();
	static	int32				ShadowOffset();
	static	uint8				ShadowAlpha();
	static	uint8				GlowAlpha();

private:
			std::vector<Decorator::ShapeRect>
								fShape;
			BRegion				fFullRegion;
			bool				fHasShadow;
			bool				fIsGlow;
			rgb_color			fGlowColor;

			BRegion				fOpaqueRegion;
			BRegion				fEdgeRegion;
			std::vector<Corner>	fCorners;
			std::vector<BRect>	fShadowRects;
			BRect				fShadowFrame;
			BRect				fBounds;
};


#endif	// WINDOW_SHAPE_H
