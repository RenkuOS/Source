/*
 * Copyright 2005-2007, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 */
#ifndef DRAWING_SUPPORT_H
#define DRAWING_SUPPORT_H


#include <SupportDefs.h>
#include <math.h>
#include <string.h>

#if defined(__aarch64__)
	// GCC's arm_neon.h trips -Werror=narrowing in C++
#	pragma GCC diagnostic push
#	pragma GCC diagnostic ignored "-Wnarrowing"
#	include <arm_neon.h>
#	pragma GCC diagnostic pop
#endif

class BRect;


// gfxset32
// * numBytes is expected to be a multiple of 4
static inline void
gfxset32(uint8* dst, uint32 color, int32 numBytes)
{
	uint64 s64 = ((uint64)color << 32) | color;
	while (numBytes >= 8) {
		*(uint64*)dst = s64;
		numBytes -= 8;
		dst += 8;
	}
	if (numBytes == 4) {
		*(uint32*)dst = color;
	}
}

union pixel32 {
	uint32	data32;
	uint8	data8[4];
};

// blend_line32
// Blends the color \a r, \a g, \a b with alpha \a a over \a pixels 32 bit
// pixels in place (B_ALPHA_OVERLAY): each color channel becomes
// ((d * (255 - a)) >> 8) + ((c * a) >> 8). The alpha byte is set to 255, as
// in the other B_ALPHA_OVERLAY paths (BLEND16, ASSIGN_ALPHA_PO), which treat
// the destination as opaque.
static inline void
blend_line32(uint8* buffer, int32 pixels, uint8 r, uint8 g, uint8 b, uint8 a)
{
	r = (r * a) >> 8;
	g = (g * a) >> 8;
	b = (b * a) >> 8;
	a = 255 - a;

#if defined(__aarch64__)
	// 8 pixels at a time, de-interleaved into B, G, R and A lanes; the same
	// arithmetic as the loop below
	const uint8x8_t factor = vdup_n_u8(a);
	const uint8x8_t blue = vdup_n_u8(b);
	const uint8x8_t green = vdup_n_u8(g);
	const uint8x8_t red = vdup_n_u8(r);
	const uint8x8_t opaque = vdup_n_u8(255);
	for (; pixels >= 8; pixels -= 8) {
		uint8x8x4_t p = vld4_u8(buffer);
		p.val[0] = vadd_u8(vshrn_n_u16(vmull_u8(p.val[0], factor), 8), blue);
		p.val[1] = vadd_u8(vshrn_n_u16(vmull_u8(p.val[1], factor), 8), green);
		p.val[2] = vadd_u8(vshrn_n_u16(vmull_u8(p.val[2], factor), 8), red);
		p.val[3] = opaque;
		vst4_u8(buffer, p);
		buffer += 32;
	}
#endif

	for (; pixels > 0; pixels--) {
		buffer[0] = ((buffer[0] * a) >> 8) + b;
		buffer[1] = ((buffer[1] * a) >> 8) + g;
		buffer[2] = ((buffer[2] * a) >> 8) + r;
		buffer[3] = 255;
		buffer += 4;
	}
}

/*!	Rounds to the nearest integer, halves always up. roundf() rounds negative
	halves down, which moves things by a pixel when they are partly above or
	left of the screen.
*/
static inline float
round_to_pixel(float value)
{
	return value < 0 ? floorf(value + 0.5f) : roundf(value);
}

void align_rect_to_pixels(BRect* rect);

#endif	// DRAWING_SUPPORT_H
