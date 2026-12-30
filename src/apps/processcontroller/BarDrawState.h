/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BAR_DRAW_STATE_H_
#define _BAR_DRAW_STATE_H_


#include <stdint.h>


struct BarDrawState {
	float		height;
	uint32_t	barColor;
	uint32_t	fractionColor;
	bool		valid;
};


static inline uint32_t
bar_color_pack(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8)
		| (uint32_t)a;
}


static inline void
bar_draw_state_reset(BarDrawState* state)
{
	state->height = 0.0f;
	state->barColor = 0;
	state->fractionColor = 0;
	state->valid = false;
}


static inline bool
bar_draw_state_changed(const BarDrawState* prev, float height,
	uint32_t barColor, uint32_t fractionColor)
{
	return !prev->valid || prev->height != height || prev->barColor != barColor
		|| prev->fractionColor != fractionColor;
}


static inline void
bar_draw_state_update(BarDrawState* state, float height, uint32_t barColor,
	uint32_t fractionColor)
{
	state->height = height;
	state->barColor = barColor;
	state->fractionColor = fractionColor;
	state->valid = true;
}


#endif	// _BAR_DRAW_STATE_H_
