/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "WindowShape.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>


static const int32 kMaxCornerRadius = 16;
static const int32 kCornerSamples = 8;

// The shadow is a gaussian blur of the window's outline.
static const float kShadowSigma = 6.0f;
static const int32 kShadowMargin = 15;
static const int32 kShadowOffset = 4;
static const uint8 kShadowAlpha = 96;

// On a dark desktop a shadow doesn't show. The window has a glow round it instead,
// with nothing to say where the light comes from.
static const uint8 kGlowAlpha = 160;


static uint8* sCoverage[kMaxCornerRadius + 1];
static pthread_once_t sCoverageOnce = PTHREAD_ONCE_INIT;
static uint8 sShadowProfile[2 * kShadowMargin + 1];
static bool sShadowProfileValid = false;
static uint8* sShadowCurve[kMaxCornerRadius + 1];
static pthread_once_t sShadowCurveOnce = PTHREAD_ONCE_INIT;


static inline uint32
shadow_edge(const uint8* profile, int32 distance)
{
	if (distance < -kShadowMargin)
		return 0;
	if (distance > kShadowMargin)
		return 255;
	return profile[distance + kShadowMargin];
}


static inline int32
shadow_curve_size(int32 radius)
{
	return radius + kShadowMargin + 2;
}


WindowShape::WindowShape()
	:
	fHasShadow(false),
	fIsGlow(false),
	fGlowColor(make_color(0, 0, 0))
{
}


bool
WindowShape::SetTo(const std::vector<Decorator::ShapeRect>& shape,
	const BRegion& fullRegion, bool hasShadow, bool isGlow,
	rgb_color glowColor)
{
	if (shape == fShape && hasShadow == fHasShadow && isGlow == fIsGlow
		&& glowColor == fGlowColor && fullRegion == fFullRegion) {
		return false;
	}

	fShape = shape;
	fFullRegion = fullRegion;
	fHasShadow = hasShadow;
	fIsGlow = isGlow;
	fGlowColor = glowColor;

	fCorners.clear();
	fShadowRects.clear();

	// What is cut off at the corners is what doesn't hide anything behind it.
	BRegion cutOff;
	for (size_t i = 0; i < shape.size(); i++) {
		const Decorator::ShapeRect& rect = shape[i];
		const float radii[4] = { rect.leftTop, rect.rightTop, rect.leftBottom,
			rect.rightBottom };

		for (int32 kind = LEFT_TOP; kind <= RIGHT_BOTTOM; kind++) {
			int32 radius = min_c((int32)radii[kind], kMaxCornerRadius);
			if (radius <= 0)
				continue;

			// The corners must lie on whole pixels, as the regions do: from
			// fractional coordinates, a corner would cover radius + 1 pixels.
			float left = kind == LEFT_TOP || kind == LEFT_BOTTOM
				? floorf(rect.rect.left) : ceilf(rect.rect.right) - radius + 1;
			float top = kind == LEFT_TOP || kind == RIGHT_TOP
				? floorf(rect.rect.top) : ceilf(rect.rect.bottom) - radius + 1;

			Corner corner;
			corner.frame.Set(left, top, left + radius - 1, top + radius - 1);
			corner.radius = radius;
			corner.kind = (corner_kind)kind;
			fCorners.push_back(corner);

			cutOff.Include(corner.frame);
		}
	}

	// A corner can be covered by another rectangle of the shape, like the
	// corner of a frame where it meets the window's tab.
	BRegion covered;
	for (size_t i = 0; i < shape.size(); i++) {
		BRegion opaque(shape[i].rect);
		// Compare with the whole pixels the region covers, as the corners
		// were snapped to them above.
		const BRect bounds = opaque.Frame();
		for (size_t k = 0; k < fCorners.size(); k++) {
			if (bounds.Contains(fCorners[k].frame))
				opaque.Exclude(fCorners[k].frame);
		}
		covered.Include(&opaque);
	}
	cutOff.Exclude(&covered);

	fEdgeRegion = cutOff;
	fEdgeRegion.IntersectWith(&fullRegion);

	fOpaqueRegion = fullRegion;
	fOpaqueRegion.Exclude(&cutOff);

	fBounds = fullRegion.Frame();
	if (hasShadow && !shape.empty()) {
		fShadowFrame = BRect();
		for (size_t i = 0; i < shape.size(); i++) {
			BRect rect = shape[i].rect;
			if (!isGlow)
				rect.OffsetBy(0, kShadowOffset);
			fShadowRects.push_back(rect);
			fShadowFrame = fShadowFrame.IsValid() ? fShadowFrame | rect : rect;
		}
		fShadowFrame.InsetBy(-kShadowMargin, -kShadowMargin);
		fBounds = fBounds | fShadowFrame;
	}

	return true;
}


bool
WindowShape::Contains(const BPoint& where) const
{
	if (!fEdgeRegion.Contains(where))
		return true;

	for (size_t i = 0; i < fCorners.size(); i++) {
		const Corner& corner = fCorners[i];
		if (!corner.frame.Contains(where))
			continue;

		const uint8* coverage = CoverageFor(corner.radius);
		if (coverage == NULL)
			return true;

		int32 column = (int32)(where.x - corner.frame.left);
		int32 row = (int32)(where.y - corner.frame.top);
		if (corner.kind == RIGHT_TOP || corner.kind == RIGHT_BOTTOM)
			column = corner.radius - 1 - column;
		if (corner.kind == LEFT_BOTTOM || corner.kind == RIGHT_BOTTOM)
			row = corner.radius - 1 - row;

		return coverage[row * corner.radius + column] >= 128;
	}
	return true;
}


/*!	Builds the coverage of a corner of the given radius.
*/
static uint8*
build_coverage(int32 radius)
{
	uint8* coverage = (uint8*)malloc(radius * radius);
	if (coverage == NULL)
		return NULL;

	for (int32 y = 0; y < radius; y++) {
		for (int32 x = 0; x < radius; x++) {
			int32 inside = 0;
			for (int32 sampleY = 0; sampleY < kCornerSamples; sampleY++) {
				for (int32 sampleX = 0; sampleX < kCornerSamples; sampleX++) {
					float dx = radius - (x + (sampleX + 0.5f) / kCornerSamples);
					float dy = radius - (y + (sampleY + 0.5f) / kCornerSamples);
					if (dx * dx + dy * dy <= (float)(radius * radius))
						inside++;
				}
			}
			coverage[y * radius + x]
				= inside * 255 / (kCornerSamples * kCornerSamples);
		}
	}

	return coverage;
}


static void
build_all_coverages()
{
	for (int32 radius = 1; radius <= kMaxCornerRadius; radius++)
		sCoverage[radius] = build_coverage(radius);
}


/*static*/ const uint8*
WindowShape::CoverageFor(int32 radius)
{
	if (radius <= 0 || radius > kMaxCornerRadius)
		return NULL;

	// Window threads, the input thread and the compositor all get here:
	// build the tables once, for all radii.
	pthread_once(&sCoverageOnce, &build_all_coverages);
	return sCoverage[radius];
}


/*static*/ const uint8*
WindowShape::ShadowProfile()
{
	if (!sShadowProfileValid) {
		for (int32 i = 0; i <= 2 * kShadowMargin; i++) {
			float distance = (float)(i - kShadowMargin);
			float value = 0.5f * (1.0f
				+ erff(distance / (kShadowSigma * (float)M_SQRT2)));
			sShadowProfile[i] = (uint8)(value * 255.0f + 0.5f);
		}
		sShadowProfileValid = true;
	}
	return sShadowProfile;
}


/*!	Builds the shadow along a corner of the given radius, by the distance from
	the centre of the corner.
*/
static uint8*
build_shadow_curve(int32 radius)
{
	const uint8* profile = WindowShape::ShadowProfile();
	const int32 size = shadow_curve_size(radius);
	uint8* curve = (uint8*)malloc(size * size);
	if (curve == NULL)
		return NULL;

	for (int32 y = 0; y < size; y++) {
		for (int32 x = 0; x < size; x++) {
			// Between two steps of the profile, or the curve would come out
			// in steps.
			float distance = radius - sqrtf((float)(x * x + y * y));
			int32 below = (int32)floorf(distance);
			uint32 fraction = (uint32)((distance - below) * 256);
			curve[y * size + x] = (shadow_edge(profile, below)
					* (256 - fraction)
				+ shadow_edge(profile, below + 1) * fraction) >> 8;
		}
	}

	return curve;
}


static void
build_all_shadow_curves()
{
	for (int32 radius = 1; radius <= kMaxCornerRadius; radius++)
		sShadowCurve[radius] = build_shadow_curve(radius);
}


/*static*/ const uint8*
WindowShape::ShadowCurveFor(int32 radius, int32& size)
{
	size = 0;
	if (radius <= 0 || radius > kMaxCornerRadius)
		return NULL;

	// as in CoverageFor()
	pthread_once(&sShadowCurveOnce, &build_all_shadow_curves);
	if (sShadowCurve[radius] != NULL)
		size = shadow_curve_size(radius);
	return sShadowCurve[radius];
}


/*static*/ int32
WindowShape::ShadowMargin()
{
	return kShadowMargin;
}


/*static*/ int32
WindowShape::ShadowOffset()
{
	return kShadowOffset;
}


/*static*/ uint8
WindowShape::ShadowAlpha()
{
	return kShadowAlpha;
}


/*static*/ uint8
WindowShape::GlowAlpha()
{
	return kGlowAlpha;
}
