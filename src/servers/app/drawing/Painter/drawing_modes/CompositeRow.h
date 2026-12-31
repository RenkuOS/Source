/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef COMPOSITE_ROW_H
#define COMPOSITE_ROW_H

/*!	B_ALPHA_COMPOSITE of whole rows of B_RGBA32 pixels at full cover, four
	pixels at a time, bit for bit the same as BLEND_COMPOSITE().

	BLEND_COMPOSITE() has three cases by destination alpha. 255 and 0 are
	exact in 16 bit lanes:
	- 255: ((c - p) * a + (p << 8)) >> 8 equals (c * a + p * (256 - a)) >> 8,
	  a sum that is never negative and at most 255 * 256, so it fits an
	  unsigned 16 bit lane; alpha becomes 255.
	- 0: the source color with alpha a.
	Any other destination alpha divides; a group of four that has one such
	pixel (that the source does not simply replace or leave alone) is done
	one pixel at a time with the macro itself.
*/

#include "DrawingMode.h"

#if defined(__SSE2__)
#	include <emmintrin.h>
#elif defined(__aarch64__)
	// GCC's arm_neon.h is not on a system include path here, and its own
	// inline functions trip -Werror=narrowing in C++
#	pragma GCC diagnostic push
#	pragma GCC diagnostic ignored "-Wnarrowing"
#	include <arm_neon.h>
#	pragma GCC diagnostic pop
#endif


//! As blend_color_hspan_alpha_pc() for one pixel at cover 255.
static inline void
composite_pixel(uint8* dst, const uint8* src)
{
	if (src[3] == 255)
		*(uint32*)dst = *(const uint32*)src;
	else if (src[3] != 0)
		BLEND_COMPOSITE16(dst, src[2], src[1], src[0], src[3] * 255);
}


#if defined(__SSE2__)

//! One bit per 32 bit lane of \a mask, as _mm_movemask_ps().
static inline int
composite_lanes(__m128i mask)
{
	return _mm_movemask_ps(_mm_castsi128_ps(mask));
}


//! \a a where \a mask is set, \a b elsewhere.
static inline __m128i
composite_select(__m128i mask, __m128i a, __m128i b)
{
	return _mm_or_si128(_mm_and_si128(mask, a), _mm_andnot_si128(mask, b));
}


//! (s * a + d * (256 - a)) >> 8 per channel, a per pixel in \a alpha16.
static inline __m128i
composite_lerp_half(__m128i s16, __m128i d16, __m128i alpha16)
{
	const __m128i k256 = _mm_set1_epi16(256);
	return _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(s16, alpha16),
		_mm_mullo_epi16(d16, _mm_sub_epi16(k256, alpha16))), 8);
}


//! composite_lerp_half() for four pixels, alpha taken from \a s.
static inline __m128i
composite_lerp(__m128i s, __m128i d)
{
	const __m128i zero = _mm_setzero_si128();
	__m128i sLow = _mm_unpacklo_epi8(s, zero);
	__m128i sHigh = _mm_unpackhi_epi8(s, zero);
	// broadcast each pixel's alpha (word 3 and 7) to its four words
	__m128i aLow = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sLow, 0xff), 0xff);
	__m128i aHigh = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sHigh, 0xff),
		0xff);
	return _mm_packus_epi16(
		composite_lerp_half(sLow, _mm_unpacklo_epi8(d, zero), aLow),
		composite_lerp_half(sHigh, _mm_unpackhi_epi8(d, zero), aHigh));
}

#elif defined(__aarch64__)

//! Whether every 32 bit lane of \a mask is set.
static inline bool
composite_all(uint32x4_t mask)
{
	return vminvq_u32(mask) != 0;
}


//! composite_lerp() for the two pixels of one half.
static inline uint16x8_t
composite_lerp_half(uint8x8_t s, uint8x8_t d, uint8x8_t alpha)
{
	uint16x8_t a = vmovl_u8(alpha);
	uint16x8_t inverse = vsubq_u16(vdupq_n_u16(256), a);
	return vshrq_n_u16(vmlaq_u16(vmulq_u16(vmovl_u8(s), a), vmovl_u8(d),
		inverse), 8);
}


//! (s * a + d * (256 - a)) >> 8 per channel, a per pixel in \a alpha.
static inline uint8x16_t
composite_lerp(uint8x16_t s, uint8x16_t d, uint8x16_t alpha)
{
	return vcombine_u8(
		vmovn_u16(composite_lerp_half(vget_low_u8(s), vget_low_u8(d),
			vget_low_u8(alpha))),
		vmovn_u16(composite_lerp_half(vget_high_u8(s), vget_high_u8(d),
			vget_high_u8(alpha))));
}

#endif


/*!	Composites \a count source pixels over \a dst at full cover, as
	composite_pixel() does for each.
*/
static inline void
composite_row(uint8* dst, const uint8* src, int32 count)
{
#if defined(__SSE2__)
	const __m128i alphaMask = _mm_set1_epi32(0xff000000);
	const __m128i zero = _mm_setzero_si128();
	for (; count >= 4; count -= 4, dst += 16, src += 16) {
		__m128i s = _mm_loadu_si128((const __m128i*)src);
		__m128i sAlpha = _mm_and_si128(s, alphaMask);
		__m128i sOpaque = _mm_cmpeq_epi32(sAlpha, alphaMask);
		if (composite_lanes(sOpaque) == 0xf) {
			_mm_storeu_si128((__m128i*)dst, s);
			continue;
		}
		__m128i sClear = _mm_cmpeq_epi32(sAlpha, zero);
		if (composite_lanes(sClear) == 0xf)
			continue;

		__m128i d = _mm_loadu_si128((const __m128i*)dst);
		__m128i dAlpha = _mm_and_si128(d, alphaMask);
		__m128i dOpaque = _mm_cmpeq_epi32(dAlpha, alphaMask);
		__m128i useSource = _mm_or_si128(sOpaque,
			_mm_cmpeq_epi32(dAlpha, zero));
		if (composite_lanes(_mm_or_si128(_mm_or_si128(useSource, sClear),
				dOpaque)) != 0xf) {
			for (int32 i = 0; i < 16; i += 4)
				composite_pixel(dst + i, src + i);
			continue;
		}
		__m128i result = composite_select(useSource, s,
			_mm_or_si128(composite_lerp(s, d), alphaMask));
		_mm_storeu_si128((__m128i*)dst, composite_select(sClear, d, result));
	}
#elif defined(__aarch64__)
	const uint32x4_t alphaMask = vdupq_n_u32(0xff000000);
	for (; count >= 4; count -= 4, dst += 16, src += 16) {
		uint8x16_t s = vld1q_u8(src);
		uint32x4_t sAlpha = vshrq_n_u32(vreinterpretq_u32_u8(s), 24);
		uint32x4_t sOpaque = vceqq_u32(sAlpha, vdupq_n_u32(255));
		if (composite_all(sOpaque)) {
			vst1q_u8(dst, s);
			continue;
		}
		uint32x4_t sClear = vceqzq_u32(sAlpha);
		if (composite_all(sClear))
			continue;

		uint8x16_t d = vld1q_u8(dst);
		uint32x4_t dAlpha = vshrq_n_u32(vreinterpretq_u32_u8(d), 24);
		uint32x4_t dOpaque = vceqq_u32(dAlpha, vdupq_n_u32(255));
		uint32x4_t useSource = vorrq_u32(sOpaque, vceqzq_u32(dAlpha));
		if (!composite_all(vorrq_u32(vorrq_u32(useSource, sClear),
				dOpaque))) {
			for (int32 i = 0; i < 16; i += 4)
				composite_pixel(dst + i, src + i);
			continue;
		}
		// each pixel's alpha in all four of its bytes
		uint8x16_t alpha = vreinterpretq_u8_u32(vmulq_n_u32(sAlpha,
			0x01010101));
		uint32x4_t blended = vorrq_u32(vreinterpretq_u32_u8(
			composite_lerp(s, d, alpha)), alphaMask);
		uint32x4_t result = vbslq_u32(useSource, vreinterpretq_u32_u8(s),
			blended);
		vst1q_u8(dst, vreinterpretq_u8_u32(
			vbslq_u32(sClear, vreinterpretq_u32_u8(d), result)));
	}
#endif
	for (; count > 0; count--, dst += 4, src += 4)
		composite_pixel(dst, src);
}


//! The B_RGBA32 pixel of an agg::rgba8.
static inline uint32
composite_source_pixel(const agg::rgba8& color)
{
	const uint32 rgba = *(const uint32*)&color;
	return (rgba & 0xff00ff00) | ((rgba & 0xff) << 16) | ((rgba >> 16) & 0xff);
}


/*!	Composites \a count colors over \a dst, with a cover for each. Runs of full
	cover are done by composite_row().
*/
static inline void
composite_color_row(uint8* dst, const agg::rgba8* colors, const uint8* covers,
	int32 count)
{
	uint32 row[64];
	while (count > 0) {
		const int32 maxRun = min_c(count, 64);
		int32 run = 0;
		while (run + 8 <= maxRun
			&& *(const uint64*)&covers[run] == ~(uint64)0) {
			for (int32 i = 0; i < 8; i++)
				row[run + i] = composite_source_pixel(colors[run + i]);
			run += 8;
		}
		for (; run < maxRun && covers[run] == 255; run++)
			row[run] = composite_source_pixel(colors[run]);
		composite_row(dst, (const uint8*)row, run);

		if (run == 0) {
			const uint16 alpha = colors->a * *covers;
			if (alpha != 0)
				BLEND_COMPOSITE16(dst, colors->r, colors->g, colors->b, alpha);
			run = 1;
		}
		dst += run * 4;
		colors += run;
		covers += run;
		count -= run;
	}
}


/*!	BLEND_COMPOSITE(dst, r, g, b, alpha) for \a count pixels, as
	blend_hline_alpha_pc_solid() does at partial alpha.
*/
static inline void
composite_solid_row(uint8* dst, uint8 r, uint8 g, uint8 b, uint8 alpha,
	int32 count)
{
#if defined(__SSE2__) || defined(__aarch64__)
	const uint32 color = ((uint32)alpha << 24) | ((uint32)r << 16)
		| ((uint32)g << 8) | b;
#endif
#if defined(__SSE2__)
	const __m128i alphaMask = _mm_set1_epi32(0xff000000);
	const __m128i zero = _mm_setzero_si128();
	const __m128i s = _mm_set1_epi32(color);
	const __m128i alpha16 = _mm_set1_epi16(alpha);
	// the source half of the lerp is the same for every pixel
	const __m128i sTimesAlpha = _mm_mullo_epi16(_mm_unpacklo_epi8(s, zero),
		alpha16);
	const __m128i inverse = _mm_sub_epi16(_mm_set1_epi16(256), alpha16);
	for (; count >= 4; count -= 4, dst += 16) {
		__m128i d = _mm_loadu_si128((const __m128i*)dst);
		__m128i dAlpha = _mm_and_si128(d, alphaMask);
		__m128i dOpaque = _mm_cmpeq_epi32(dAlpha, alphaMask);
		__m128i dClear = _mm_cmpeq_epi32(dAlpha, zero);
		if (composite_lanes(_mm_or_si128(dOpaque, dClear)) != 0xf) {
			for (int32 i = 0; i < 16; i += 4)
				BLEND_COMPOSITE((dst + i), r, g, b, alpha);
			continue;
		}
		__m128i low = _mm_srli_epi16(_mm_add_epi16(sTimesAlpha,
			_mm_mullo_epi16(_mm_unpacklo_epi8(d, zero), inverse)), 8);
		__m128i high = _mm_srli_epi16(_mm_add_epi16(sTimesAlpha,
			_mm_mullo_epi16(_mm_unpackhi_epi8(d, zero), inverse)), 8);
		__m128i blended = _mm_or_si128(_mm_packus_epi16(low, high),
			alphaMask);
		_mm_storeu_si128((__m128i*)dst, composite_select(dClear, s, blended));
	}
#elif defined(__aarch64__)
	const uint32x4_t s = vdupq_n_u32(color);
	const uint16x8_t sTimesAlpha = vmulq_n_u16(
		vmovl_u8(vget_low_u8(vreinterpretq_u8_u32(s))), alpha);
	const uint16x8_t inverse = vdupq_n_u16(256 - alpha);
	const uint32x4_t alphaMask = vdupq_n_u32(0xff000000);
	for (; count >= 4; count -= 4, dst += 16) {
		uint8x16_t d = vld1q_u8(dst);
		uint32x4_t dAlpha = vshrq_n_u32(vreinterpretq_u32_u8(d), 24);
		uint32x4_t dClear = vceqzq_u32(dAlpha);
		if (!composite_all(vorrq_u32(vceqq_u32(dAlpha, vdupq_n_u32(255)),
				dClear))) {
			for (int32 i = 0; i < 16; i += 4)
				BLEND_COMPOSITE((dst + i), r, g, b, alpha);
			continue;
		}
		uint8x8_t low = vshrn_n_u16(vmlaq_u16(sTimesAlpha,
			vmovl_u8(vget_low_u8(d)), inverse), 8);
		uint8x8_t high = vshrn_n_u16(vmlaq_u16(sTimesAlpha,
			vmovl_u8(vget_high_u8(d)), inverse), 8);
		uint32x4_t blended = vorrq_u32(
			vreinterpretq_u32_u8(vcombine_u8(low, high)), alphaMask);
		vst1q_u8(dst, vreinterpretq_u8_u32(vbslq_u32(dClear, s, blended)));
	}
#endif
	for (; count > 0; count--, dst += 4)
		BLEND_COMPOSITE(dst, r, g, b, alpha);
}


#endif // COMPOSITE_ROW_H
