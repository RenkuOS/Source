/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "AutoBrightnessLogic.h"

#include <math.h>
#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

#define CHECK_NEAR(a, b, eps) CHECK(fabsf((a) - (b)) <= (eps))

#define RUN_TEST(fn) \
	do { \
		sTests++; \
		fn(); \
	} while (0)


static void
test_parse_lux()
{
	uint32_t lux = 999;

	CHECK(als_parse_lux("27\n", &lux));
	CHECK(lux == 27);

	CHECK(als_parse_lux("  0 \r\n", &lux));
	CHECK(lux == 0);

	CHECK(als_parse_lux("1500", &lux));
	CHECK(lux == 1500);

	// Very large lux clamps to kMaxLux instead of overflowing
	CHECK(als_parse_lux("9999999", &lux));
	CHECK(lux == 100000U);

	// Invalid inputs rejected
	CHECK(!als_parse_lux(NULL, &lux));
	CHECK(!als_parse_lux("", &lux));
	CHECK(!als_parse_lux("   \n", &lux));
	CHECK(!als_parse_lux("-5\n", &lux));
	CHECK(!als_parse_lux("abc\n", &lux));
	CHECK(!als_parse_lux("12xyz\n", &lux));
}


static void
test_screen_brightness_curve()
{
	// Anchor points
	CHECK_NEAR(als_lux_to_screen_brightness(0), 0.15f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(10), 0.25f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(30), 0.40f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(100), 0.58f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(300), 0.78f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(800), 0.92f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(2000), 1.00f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(50000), 1.00f, 0.001f);

	// Midpoint interpolation: 5 lux -> midpoint(0.15, 0.25) = 0.20
	CHECK_NEAR(als_lux_to_screen_brightness(5), 0.20f, 0.001f);

	// Strict monotonicity across full range
	float prev = 0.0f;
	for (uint32_t lux = 0; lux <= 2500; lux += 10) {
		float b = als_lux_to_screen_brightness(lux);
		CHECK(b >= prev - 0.0001f);
		CHECK(b >= 0.15f && b <= 1.00f);
		prev = b;
	}
}


static void
test_kbd_backlight_hysteresis()
{
	// Dark room: turns on brightly (180 at 0 lux)
	CHECK(als_lux_to_kbd_backlight(0, 0) == 180);
	// Dim indoor (40 lux): turns on softly (40)
	CHECK(als_lux_to_kbd_backlight(40, 0) == 40);
	// Midpoint (20 lux): ~110
	uint8_t mid = als_lux_to_kbd_backlight(20, 0);
	CHECK(mid >= 105 && mid <= 115);

	// Hysteresis band (41..64 lux): stays OFF if already OFF
	CHECK(als_lux_to_kbd_backlight(50, 0) == 0);
	CHECK(als_lux_to_kbd_backlight(64, 0) == 0);

	// Hysteresis band (41..64 lux): stays ON (dim) if already ON
	CHECK(als_lux_to_kbd_backlight(50, 80) == 40);
	CHECK(als_lux_to_kbd_backlight(64, 40) == 40);

	// Bright room (>= 65 lux): turns OFF cleanly
	CHECK(als_lux_to_kbd_backlight(65, 180) == 0);
	CHECK(als_lux_to_kbd_backlight(500, 180) == 0);
}


static void
test_step_toward()
{
	CHECK_NEAR(als_step_toward(0.40f, 0.50f, 0.02f), 0.42f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.50f, 0.40f, 0.02f), 0.48f, 0.0001f);
	// Snap to target when within maxStep
	CHECK_NEAR(als_step_toward(0.49f, 0.50f, 0.02f), 0.50f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.51f, 0.50f, 0.02f), 0.50f, 0.0001f);
	// Non-positive step leaves value unchanged
	CHECK_NEAR(als_step_toward(0.40f, 0.80f, 0.0f), 0.40f, 0.0001f);
}


static void
test_controller_deadband_and_manual_bias()
{
	als_controller state;
	als_controller_init(&state);

	float targetScreen = 0.0f;
	uint8_t targetKbd = 0;
	bool screenChanged = false;
	bool kbdChanged = false;

	// Initial sample at 30 lux (screen curve = 0.40, kbd backlight = 75)
	bool changed = als_controller_update(&state, 30, true, 0.80f, true, 0,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(changed);
	CHECK(screenChanged);
	CHECK(kbdChanged);
	CHECK_NEAR(targetScreen, 0.40f, 0.005f);
	CHECK(targetKbd == 75);

	// Tiny lux jitter (30 -> 31 -> 29) stays within deadband -> no update
	changed = als_controller_update(&state, 31, true, targetScreen, true,
		targetKbd, &targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed);
	CHECK(!screenChanged && !kbdChanged);
	changed = als_controller_update(&state, 29, true, targetScreen, true,
		targetKbd, &targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed);
	CHECK(!screenChanged && !kbdChanged);

	// User manually presses F2 to raise brightness by +0.20 (0.40 -> 0.60)
	// Controller must detect manual override and record +0.20 bias instead of
	// fighting the user back down to 0.40!
	changed = als_controller_update(&state, 30, true, 0.60f, true, targetKbd,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed);
	CHECK_NEAR(state.user_bias, 0.20f, 0.005f);

	// Now room gets bright (300 lux -> base 0.78 + bias 0.20 = 0.98)
	// Run a few samples so EMA converges
	for (int i = 0; i < 12; i++) {
		changed = als_controller_update(&state, 300, true,
			i == 0 ? 0.60f : targetScreen, true, targetKbd,
			&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	}
	CHECK(targetScreen >= 0.90f && targetScreen <= 1.00f);
	CHECK(targetKbd == 0);
}


static void
test_controller_without_observed_screen()
{
	als_controller state;
	als_controller_init(&state);

	float targetScreen = 0.0f;
	uint8_t targetKbd = 0;
	bool screenChanged = false;
	bool kbdChanged = false;

	// In --dry-run / --no-screen / failed GetBrightness() mode, observedScreen
	// stays at a fixed placeholder (0.5f) with hasObservedScreen = false.
	// The controller must never misinterpret that placeholder as a manual user
	// override or accumulate spurious user_bias.
	bool changed = als_controller_update(&state, 10, false, 0.5f, true, 0,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(changed);
	CHECK_NEAR(targetScreen, 0.25f, 0.005f);
	CHECK_NEAR(state.user_bias, 0.0f, 0.0001f);

	for (int i = 0; i < 5; i++) {
		changed = als_controller_update(&state, 10, false, 0.5f, true,
			targetKbd, &targetScreen, &targetKbd, &screenChanged, &kbdChanged);
		CHECK(!changed);
		CHECK_NEAR(state.user_bias, 0.0f, 0.0001f);
		CHECK_NEAR(targetScreen, 0.25f, 0.005f);
	}

	for (int i = 0; i < 12; i++) {
		als_controller_update(&state, 300, false, 0.5f, true, targetKbd,
			&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
		CHECK_NEAR(state.user_bias, 0.0f, 0.0001f);
	}
	CHECK_NEAR(targetScreen, 0.78f, 0.03f);
}


static void
test_controller_display_only_mode()
{
	als_controller state;
	als_controller_init(&state);

	float targetScreen = 0.0f;
	uint8_t targetKbd = 0;
	bool screenChanged = false;
	bool kbdChanged = false;

	// With --no-kbd or missing /dev/misc/kbd_backlight (hasObservedKbd = false,
	// observedKbd = 0), dim light (<= 40 lux) must not trigger kbdChanged or
	// undo small (< 0.03) manual screen tweaks on steady polls.
	bool changed = als_controller_update(&state, 10, true, 0.50f, false, 0,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(changed && screenChanged && !kbdChanged);
	CHECK_NEAR(targetScreen, 0.25f, 0.005f);

	for (int i = 0; i < 5; i++) {
		changed = als_controller_update(&state, 10, true, 0.27f, false, 0,
			&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
		CHECK(!changed && !screenChanged && !kbdChanged);
	}
}


static void
test_controller_manual_kbd_override()
{
	als_controller state;
	als_controller_init(&state);

	float targetScreen = 0.0f;
	uint8_t targetKbd = 0;
	bool screenChanged = false;
	bool kbdChanged = false;

	// At 50 lux (hysteresis band, kbd ON = 40), user sets kbdbacklight 150:
	// must retain 150 instead of reverting to 40 on the next poll.
	bool changed = als_controller_update(&state, 50, true, 0.45f, true, 40,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(changed && targetKbd == 40);

	changed = als_controller_update(&state, 50, true, targetScreen, true, 150,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed && !kbdChanged && targetKbd == 150 && state.kbd_bias == 110);

	changed = als_controller_update(&state, 50, true, targetScreen, true, 150,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed && targetKbd == 150);

	// In a dark room (20 lux -> 110), user sets kbdbacklight 0: stays off.
	als_controller_init(&state);
	changed = als_controller_update(&state, 20, true, 0.30f, true, 0,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(changed && targetKbd == 110);

	changed = als_controller_update(&state, 20, true, targetScreen, true, 0,
		&targetScreen, &targetKbd, &screenChanged, &kbdChanged);
	CHECK(!changed && !kbdChanged && targetKbd == 0 && state.kbd_bias == -110);
}


int
main()
{
	RUN_TEST(test_parse_lux);
	RUN_TEST(test_screen_brightness_curve);
	RUN_TEST(test_kbd_backlight_hysteresis);
	RUN_TEST(test_step_toward);
	RUN_TEST(test_controller_deadband_and_manual_bias);
	RUN_TEST(test_controller_without_observed_screen);
	RUN_TEST(test_controller_display_only_mode);
	RUN_TEST(test_controller_manual_kbd_override);

	printf("AutoBrightnessTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
