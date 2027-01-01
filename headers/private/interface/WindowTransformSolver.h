/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _WINDOW_TRANSFORM_SOLVER_H
#define _WINDOW_TRANSFORM_SOLVER_H


#include <math.h>
#include <stddef.h>
#include <stdint.h>

#ifndef HOST_UNIT_TEST
#include <Rect.h>
#include <SupportDefs.h>
#endif


namespace BPrivate {

static const int32 kMaxWindowTransforms = 64;
static const uint32 kMaxWindowTransformDurationMs = 2000;
static const float kMaxWindowTransformCoord = 32768.0f;


static inline bool
_IsFiniteTransformFloat(float v)
{
	return v == v && (v - v) == 0.0f;
}


static inline bool
ValidateWindowTransformTarget(const BRect& t)
{
	if (!_IsFiniteTransformFloat(t.left) || !_IsFiniteTransformFloat(t.top)
		|| !_IsFiniteTransformFloat(t.right)
		|| !_IsFiniteTransformFloat(t.bottom)
		|| t.left < -kMaxWindowTransformCoord
		|| t.top < -kMaxWindowTransformCoord
		|| t.right > kMaxWindowTransformCoord
		|| t.bottom > kMaxWindowTransformCoord) {
		return false;
	}
	float w = t.right - t.left + 1.0f;
	float h = t.bottom - t.top + 1.0f;
	return w >= 4.0f && h >= 4.0f && w <= kMaxWindowTransformCoord
		&& h <= kMaxWindowTransformCoord;
}


static inline float
EaseOutCubicProgress(bigtime_t now, bigtime_t startTime, bigtime_t durationUs)
{
	if (durationUs <= 0 || now - startTime >= durationUs)
		return 1.0f;
	if (now <= startTime)
		return 0.0f;
	float inv = 1.0f - (float)(now - startTime) / (float)durationUs;
	return 1.0f - inv * inv * inv;
}


static inline BRect
InterpolateTransformRect(const BRect& from, const BRect& to, float t)
{
	if (t <= 0.0f)
		return from;
	if (t >= 1.0f)
		return to;
	return BRect(from.left + (to.left - from.left) * t,
		from.top + (to.top - from.top) * t,
		from.right + (to.right - from.right) * t,
		from.bottom + (to.bottom - from.bottom) * t);
}


static inline uint8
InterpolateTransformAlpha(uint8 from, uint8 to, float t)
{
	if (t <= 0.0f)
		return from;
	if (t >= 1.0f)
		return to;
	float v = (float)from + ((float)to - (float)from) * t + 0.5f;
	return v < 0.0f ? 0 : (v > 255.0f ? 255 : (uint8)v);
}


static inline void
ComputeScaledSourceRow(int32 dstY, int32 dstOriginY, int32 dstH, int32 srcH,
	int32& outY0, int32& outY1, uint32& outFy)
{
	if (srcH <= 1 || dstH <= 0) {
		outY0 = outY1 = 0;
		outFy = 0;
		return;
	}
	int64 num = (((int64)dstY - (int64)dstOriginY) * 2 + 1) * (int64)srcH;
	int64 fixed = (num * 32768LL) / (int64)dstH - 32768LL;
	int64 maxFixed = (int64)(srcH - 1) * 65536LL;
	fixed = fixed < 0 ? 0 : (fixed > maxFixed ? maxFixed : fixed);
	outY0 = (int32)(fixed >> 16);
	outY1 = (outY0 + 1 < srcH) ? (outY0 + 1) : outY0;
	outFy = (uint32)((fixed >> 8) & 0xFF);
}


static inline uint32
_LerpBgra32(uint32 a, uint32 b, uint32 w)
{
	uint32 inv = 256 - w;
	uint32 rb = (((a & 0x00FF00FFu) * inv + (b & 0x00FF00FFu) * w + 0x00800080u)
		>> 8) & 0x00FF00FFu;
	uint32 ga = ((((a >> 8) & 0x00FF00FFu) * inv
		+ ((b >> 8) & 0x00FF00FFu) * w + 0x00800080u) & 0xFF00FF00u);
	return rb | ga;
}


static inline void
ScaleWindowRowBgra32(uint32* dstRow, int32 dstLeft, int32 dstRight,
	int32 dstOriginX, int32 dstW, const uint32* srcRow0, const uint32* srcRow1,
	int32 srcW, uint32 fy, uint8 alpha, bool useSourceAlpha = false,
	int32 srcMinX = 0, int32 srcMaxX = -1)
{
	if (dstRow == NULL || srcRow0 == NULL || srcRow1 == NULL
		|| dstLeft > dstRight || dstW <= 0 || srcW <= 0 || alpha == 0)
		return;
	if (fy > 256)
		fy = 256;
	if (srcMinX < 0)
		srcMinX = 0;
	if (srcMaxX < 0 || srcMaxX >= srcW)
		srcMaxX = srcW - 1;
	if (srcMinX > srcMaxX)
		return;

	const int64 stepX = ((int64)srcW * 65536LL) / (int64)dstW;
	const int64 minX = (int64)srcMinX * 65536LL;
	const int64 maxX = (int64)srcMaxX * 65536LL;
	int64 num = (((int64)dstLeft - (int64)dstOriginX) * 2 + 1) * (int64)srcW;
	int64 fixedX = (num * 32768LL) / (int64)dstW - 32768LL;
	const uint32 wAlpha = (uint32)alpha + (alpha >> 7);
	const int64 count = (int64)dstRight - (int64)dstLeft + 1;
	for (int64 i = 0; i < count; i++, dstRow++, fixedX += stepX) {
		int64 clamped = fixedX < minX ? minX : (fixedX > maxX ? maxX : fixedX);
		int32 x0 = (int32)(clamped >> 16);
		int32 x1 = (x0 + 1 <= srcMaxX) ? (x0 + 1) : x0;
		uint32 fx = (uint32)((clamped >> 8) & 0xFF);
		uint32 top = _LerpBgra32(srcRow0[x0], srcRow0[x1], fx);
		uint32 sample = fy == 0 ? top
			: _LerpBgra32(top, _LerpBgra32(srcRow1[x0], srcRow1[x1], fx), fy);
		uint32 cov = useSourceAlpha
			? ((alpha == 255) ? ((sample >> 24) & 0xFFu)
				: (((sample >> 24) & 0xFFu) * (uint32)alpha) / 255u)
			: (uint32)alpha;
		if (cov == 0)
			continue;
		*dstRow = (cov == 255 ? sample : _LerpBgra32(*dstRow, sample,
			useSourceAlpha ? (cov + (cov >> 7)) : wAlpha)) | 0xFF000000u;
	}
}

}	// namespace BPrivate


#endif	// _WINDOW_TRANSFORM_SOLVER_H
