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
static const float kMinScreenBrightness = 0.15f;
static const float kMaxScreenBrightness = 1.00f;
static const float kScreenDeadband = 0.025f;
static const float kManualOverrideThreshold = 0.03f;
static const float kMaxUserBias = 0.50f;
static const float kLuxEmaAlpha = 0.35f;

static const uint32_t kKbdOnMaxLux = 40U;
static const uint32_t kKbdOffMinLux = 65U;
static const uint8_t kKbdMaxLevel = 180U;
static const uint8_t kKbdMinOnLevel = 40U;
static const uint8_t kKbdDeadband = 5U;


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
	if (value < low)
		return low;
	if (value > high)
		return high;
	return value;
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
	state->filtered_lux = 0.0f;
	state->last_applied_screen = 0.0f;
	state->last_applied_kbd = 0U;
	state->user_bias = 0.0f;
}


bool
als_controller_update(als_controller* state, uint32_t rawLux,
	bool hasObservedScreen, float observedScreen, uint8_t observedKbd,
	float* outScreen, uint8_t* outKbd)
{
	if (state == NULL || outScreen == NULL || outKbd == NULL)
		return false;

	if (rawLux > kMaxLux)
		rawLux = kMaxLux;

	if (!state->initialized) {
		state->initialized = true;
		state->filtered_lux = (float)rawLux;
		float targetScreen = als_lux_to_screen_brightness(rawLux);
		uint8_t targetKbd = als_lux_to_kbd_backlight(rawLux, observedKbd);
		state->last_applied_screen = targetScreen;
		state->last_applied_kbd = targetKbd;
		*outScreen = targetScreen;
		*outKbd = targetKbd;
		return true;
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

	state->filtered_lux = kLuxEmaAlpha * (float)rawLux
		+ (1.0f - kLuxEmaAlpha) * state->filtered_lux;

	uint32_t smoothLux = (uint32_t)(state->filtered_lux + 0.5f);
	float desiredScreen = clamp_float(
		als_lux_to_screen_brightness(smoothLux) + state->user_bias,
		kMinScreenBrightness, kMaxScreenBrightness);
	uint8_t desiredKbd = als_lux_to_kbd_backlight(smoothLux, observedKbd);

	bool screenChanged = fabsf(desiredScreen - state->last_applied_screen)
		>= kScreenDeadband;
	int kbdDelta = (int)desiredKbd - (int)observedKbd;
	if (kbdDelta < 0)
		kbdDelta = -kbdDelta;
	bool kbdChanged = (desiredKbd == 0) != (observedKbd == 0)
		|| kbdDelta >= (int)kKbdDeadband;

	if (screenChanged)
		state->last_applied_screen = desiredScreen;
	if (kbdChanged)
		state->last_applied_kbd = desiredKbd;

	*outScreen = state->last_applied_screen;
	*outKbd = kbdChanged ? desiredKbd : observedKbd;
	return screenChanged || kbdChanged;
}
