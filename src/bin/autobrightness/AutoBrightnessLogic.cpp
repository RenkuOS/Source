/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure ambient-light-sensor (ALS) brightness curve, hysteresis, EMA filter,
 * and manual-override bias logic.
 */


#include "AutoBrightnessLogic.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>


static const uint32_t kMaxLux = 100000U;
static const float kMinScreenBrightness = 0.05f;
static const float kMaxScreenBrightness = 1.00f;
static const float kScreenDeadband = 0.025f;
static const float kManualOverrideThreshold = 0.03f;
static const float kMaxUserBias = 1.00f;
static const float kLuxEmaAlpha = 0.35f;

static const uint32_t kKbdOnMaxLux = 40U;
static const uint32_t kKbdOffMinLux = 65U;
static const uint8_t kKbdMaxLevel = 180U;
static const uint8_t kKbdMinOnLevel = 40U;
static const uint8_t kKbdDeadband = 5U;
static const uint8_t kKbdManualOverrideThreshold = 8U;


typedef struct lux_knot {
	uint32_t	lux;
	float		brightness;
} lux_knot;


static const lux_knot kScreenCurve[] = {
	{    0U, 0.15f },
	{   10U, 0.25f },
	{   30U, 0.40f },
	{  100U, 0.58f },
	{  300U, 0.78f },
	{  800U, 0.92f },
	{ 2000U, 1.00f },
};


static float
clamp_float(float value, float low, float high)
{
	return value < low ? low : (value > high ? high : value);
}


static int
clamp_int(int value, int low, int high)
{
	return value < low ? low : (value > high ? high : value);
}


static int
abs_int(int value)
{
	return value < 0 ? -value : value;
}


bool
als_parse_lux(const char* text, uint32_t* outLux)
{
	if (text == NULL || outLux == NULL)
		return false;

	const char* p = text;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p < '0' || *p > '9')
		return false;

	errno = 0;
	char* end = NULL;
	unsigned long value = strtoul(p, &end, 10);
	if (end == p)
		return false;

	while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
		end++;
	if (*end != '\0')
		return false;

	if (errno == ERANGE || value > kMaxLux)
		*outLux = kMaxLux;
	else
		*outLux = (uint32_t)value;
	return true;
}


float
als_lux_to_screen_brightness(uint32_t lux)
{
	const size_t count = sizeof(kScreenCurve) / sizeof(kScreenCurve[0]);
	if (lux <= kScreenCurve[0].lux)
		return kScreenCurve[0].brightness;

	for (size_t i = 1; i < count; i++) {
		if (lux <= kScreenCurve[i].lux) {
			uint32_t span = kScreenCurve[i].lux - kScreenCurve[i - 1].lux;
			float fraction = (float)(lux - kScreenCurve[i - 1].lux)
				/ (float)span;
			return kScreenCurve[i - 1].brightness
				+ fraction * (kScreenCurve[i].brightness
					- kScreenCurve[i - 1].brightness);
		}
	}

	return kScreenCurve[count - 1].brightness;
}


uint8_t
als_lux_to_kbd_backlight(uint32_t lux, uint8_t currentLevel)
{
	if (lux >= kKbdOffMinLux)
		return 0U;

	if (lux > kKbdOnMaxLux)
		return currentLevel > 0 ? kKbdMinOnLevel : 0U;

	// Linear taper from kKbdMaxLevel at 0 lux down to kKbdMinOnLevel at 40 lux
	uint32_t span = kKbdMaxLevel - kKbdMinOnLevel;
	uint32_t drop = (span * lux + (kKbdOnMaxLux / 2U)) / kKbdOnMaxLux;
	return (uint8_t)(kKbdMaxLevel - drop);
}


float
als_step_toward(float current, float target, float maxStep)
{
	if (maxStep <= 0.0f)
		return current;

	float delta = target - current;
	if (fabsf(delta) <= maxStep)
		return target;

	return current + (delta > 0.0f ? maxStep : -maxStep);
}


void
als_controller_init(als_controller* state)
{
	if (state == NULL)
		return;
	state->initialized = false;
	state->kbd_manual_off = false;
	state->filtered_lux = 0.0f;
	state->last_applied_screen = 0.0f;
	state->last_applied_kbd = 0U;
	state->user_bias = 0.0f;
	state->kbd_bias = 0;
}


bool
als_controller_update(als_controller* state, uint32_t rawLux,
	bool hasObservedScreen, float observedScreen,
	bool hasObservedKbd, uint8_t observedKbd,
	float* outScreen, uint8_t* outKbd,
	bool* outScreenChanged, bool* outKbdChanged)
{
	if (state == NULL || outScreen == NULL || outKbd == NULL) {
		if (outScreenChanged != NULL)
			*outScreenChanged = false;
		if (outKbdChanged != NULL)
			*outKbdChanged = false;
		return false;
	}

	if (rawLux > kMaxLux)
		rawLux = kMaxLux;

	if (!state->initialized) {
		state->initialized = true;
		state->filtered_lux = (float)rawLux;
		float targetScreen = als_lux_to_screen_brightness(rawLux);
		uint8_t targetKbd = als_lux_to_kbd_backlight(rawLux,
			hasObservedKbd ? observedKbd : 0U);
		state->last_applied_screen = targetScreen;
		state->last_applied_kbd = targetKbd;
		*outScreen = targetScreen;
		*outKbd = targetKbd;
		bool screenChanged = true;
		bool kbdChanged = hasObservedKbd;
		if (outScreenChanged != NULL)
			*outScreenChanged = screenChanged;
		if (outKbdChanged != NULL)
			*outKbdChanged = kbdChanged;
		return screenChanged || kbdChanged;
	}

	// Detect manual F1/F2 or Preferences -> Screen override and preserve it
	// as a signed bias on the curve instead of fighting the user.
	if (hasObservedScreen
		&& fabsf(observedScreen - state->last_applied_screen)
			>= kManualOverrideThreshold) {
		float baseAtPrev = als_lux_to_screen_brightness(
			(uint32_t)(state->filtered_lux + 0.5f));
		state->user_bias = clamp_float(observedScreen - baseAtPrev,
			-kMaxUserBias, kMaxUserBias);
		state->last_applied_screen = observedScreen;
	}

	// Detect manual keyboard backlight override (e.g. kbdbacklight / F5/F6)
	// and preserve it without breaking bright-room off or dark-room off.
	if (hasObservedKbd
		&& abs_int((int)observedKbd - (int)state->last_applied_kbd)
			>= (int)kKbdManualOverrideThreshold) {
		if (observedKbd == 0U) {
			state->kbd_manual_off = true;
			state->kbd_bias = 0;
		} else {
			uint8_t baseKbdAtPrev = als_lux_to_kbd_backlight(
				(uint32_t)(state->filtered_lux + 0.5f), observedKbd);
			state->kbd_manual_off = false;
			state->kbd_bias = (int16_t)clamp_int(
				(int)observedKbd - (int)baseKbdAtPrev, -255, 255);
		}
		state->last_applied_kbd = observedKbd;
	}

	state->filtered_lux = kLuxEmaAlpha * (float)rawLux
		+ (1.0f - kLuxEmaAlpha) * state->filtered_lux;

	// Apply the auto curve (15% floor at 0 lux), add any manual user bias,
	// and keep a 5% visible safety floor so automatic drops never go black.
	uint32_t smoothLux = (uint32_t)(state->filtered_lux + 0.5f);
	float desiredScreen = clamp_float(
		als_lux_to_screen_brightness(smoothLux) + state->user_bias,
		kMinScreenBrightness, kMaxScreenBrightness);

	uint8_t baseKbd = als_lux_to_kbd_backlight(smoothLux,
		hasObservedKbd ? state->last_applied_kbd : 0U);
	uint8_t desiredKbd = (baseKbd == 0U || state->kbd_manual_off)
		? 0U : (uint8_t)clamp_int((int)baseKbd + (int)state->kbd_bias, 1, 255);

	bool screenChanged = fabsf(desiredScreen - state->last_applied_screen)
		>= kScreenDeadband;
	bool kbdChanged = hasObservedKbd
		&& ((desiredKbd == 0) != (state->last_applied_kbd == 0)
			|| abs_int((int)desiredKbd - (int)state->last_applied_kbd)
				>= (int)kKbdDeadband);

	if (screenChanged)
		state->last_applied_screen = desiredScreen;
	if (kbdChanged)
		state->last_applied_kbd = desiredKbd;

	*outScreen = state->last_applied_screen;
	*outKbd = hasObservedKbd ? state->last_applied_kbd : desiredKbd;
	if (outScreenChanged != NULL)
		*outScreenChanged = screenChanged;
	if (outKbdChanged != NULL)
		*outKbdChanged = kbdChanged;
	return screenChanged || kbdChanged;
}
