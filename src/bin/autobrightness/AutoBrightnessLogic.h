/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _AUTO_BRIGHTNESS_LOGIC_H
#define _AUTO_BRIGHTNESS_LOGIC_H


#include <stddef.h>
#include <stdint.h>


typedef struct als_controller {
	bool		initialized;
	bool		kbd_manual_off;
	float		filtered_lux;
	float		last_applied_screen;
	uint8_t		last_applied_kbd;
	float		user_bias;
	int16_t		kbd_bias;
} als_controller;


bool		als_parse_lux(const char* text, uint32_t* outLux);
float		als_lux_to_screen_brightness(uint32_t lux);
uint8_t		als_lux_to_kbd_backlight(uint32_t lux, uint8_t currentLevel);
float		als_step_toward(float current, float target, float maxStep);

void		als_controller_init(als_controller* state);
bool		als_controller_update(als_controller* state, uint32_t rawLux,
				bool hasObservedScreen, float observedScreen,
				bool hasObservedKbd, uint8_t observedKbd,
				float* outScreen, uint8_t* outKbd,
				bool* outScreenChanged, bool* outKbdChanged);


#endif // _AUTO_BRIGHTNESS_LOGIC_H
