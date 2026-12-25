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
#define RUN_TEST(fn) do { sTests++; fn(); } while (0)


struct ControllerHarness {
	als_controller	state;
	float			screen;
	uint8_t			kbd;
	bool			screenChanged;
	bool			kbdChanged;

	ControllerHarness()
		:
		screen(0.0f),
		kbd(0),
		screenChanged(false),
		kbdChanged(false)
	{
		als_controller_init(&state);
	}

	bool Step(uint32_t lux, bool hasScreen, float obsScreen, bool hasKbd,
		uint8_t obsKbd)
	{
		return als_controller_update(&state, lux, hasScreen, obsScreen,
			hasKbd, obsKbd, &screen, &kbd, &screenChanged, &kbdChanged);
	}
};


static void
test_parse_lux()
{
	uint32_t lux = 999;

	CHECK(als_parse_lux("27\n", &lux) && lux == 27);
	CHECK(als_parse_lux("  0 \r\n", &lux) && lux == 0);
	CHECK(als_parse_lux("1500", &lux) && lux == 1500);
	CHECK(als_parse_lux("9999999", &lux) && lux == 100000U);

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
	CHECK_NEAR(als_lux_to_screen_brightness(0), 0.15f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(10), 0.25f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(30), 0.40f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(100), 0.58f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(300), 0.78f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(800), 0.92f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(2000), 1.00f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(50000), 1.00f, 0.001f);
	CHECK_NEAR(als_lux_to_screen_brightness(5), 0.20f, 0.001f);

	float prev = 0.0f;
	for (uint32_t lux = 0; lux <= 2500; lux += 10) {
		float b = als_lux_to_screen_brightness(lux);
		CHECK(b >= prev - 0.0001f && b >= 0.15f && b <= 1.00f);
		prev = b;
	}
}


static void
test_kbd_backlight_hysteresis()
{
	CHECK(als_lux_to_kbd_backlight(0, 0) == 180);
	CHECK(als_lux_to_kbd_backlight(40, 0) == 40);
	uint8_t mid = als_lux_to_kbd_backlight(20, 0);
	CHECK(mid >= 105 && mid <= 115);

	CHECK(als_lux_to_kbd_backlight(50, 0) == 0);
	CHECK(als_lux_to_kbd_backlight(64, 0) == 0);
	CHECK(als_lux_to_kbd_backlight(50, 80) == 40);
	CHECK(als_lux_to_kbd_backlight(64, 40) == 40);
	CHECK(als_lux_to_kbd_backlight(65, 180) == 0);
	CHECK(als_lux_to_kbd_backlight(500, 180) == 0);
}


static void
test_step_toward()
{
	CHECK_NEAR(als_step_toward(0.40f, 0.50f, 0.02f), 0.42f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.50f, 0.40f, 0.02f), 0.48f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.49f, 0.50f, 0.02f), 0.50f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.51f, 0.50f, 0.02f), 0.50f, 0.0001f);
	CHECK_NEAR(als_step_toward(0.40f, 0.80f, 0.0f), 0.40f, 0.0001f);
}


static void
test_controller_deadband_and_manual_bias()
{
	ControllerHarness h;

	CHECK(h.Step(30, true, 0.80f, true, 0) && h.screenChanged && h.kbdChanged);
	CHECK_NEAR(h.screen, 0.40f, 0.005f);
	CHECK(h.kbd == 75);

	CHECK(!h.Step(31, true, h.screen, true, h.kbd)
		&& !h.screenChanged && !h.kbdChanged);
	CHECK(!h.Step(29, true, h.screen, true, h.kbd)
		&& !h.screenChanged && !h.kbdChanged);

	// Manual +0.20 bias stays active as ambient light rises to 300 lux.
	CHECK(!h.Step(30, true, 0.60f, true, h.kbd));
	CHECK_NEAR(h.state.user_bias, 0.20f, 0.005f);

	for (int i = 0; i < 12; i++)
		h.Step(300, true, i == 0 ? 0.60f : h.screen, true, h.kbd);
	CHECK(h.screen >= 0.90f && h.screen <= 1.00f);
	CHECK(h.kbd == 0);
}


static void
test_controller_without_observed_screen()
{
	ControllerHarness h;

	CHECK(h.Step(10, false, 0.5f, true, 0));
	CHECK_NEAR(h.screen, 0.25f, 0.005f);
	CHECK_NEAR(h.state.user_bias, 0.0f, 0.0001f);

	for (int i = 0; i < 12; i++) {
		h.Step(300, false, 0.5f, true, h.kbd);
		CHECK_NEAR(h.state.user_bias, 0.0f, 0.0001f);
	}
	CHECK_NEAR(h.screen, 0.78f, 0.03f);
}


static void
test_controller_display_only_mode()
{
	ControllerHarness h;

	CHECK(h.Step(10, true, 0.50f, false, 0)
		&& h.screenChanged && !h.kbdChanged);
	CHECK_NEAR(h.screen, 0.25f, 0.005f);

	for (int i = 0; i < 5; i++) {
		CHECK(!h.Step(10, true, 0.27f, false, 0)
			&& !h.screenChanged && !h.kbdChanged);
	}
}


static void
test_controller_manual_kbd_override()
{
	ControllerHarness h;

	// At 50 lux (kbd ON = 40), user raises keyboard backlight to 150.
	CHECK(h.Step(50, true, 0.45f, true, 40) && h.kbd == 40);
	CHECK(!h.Step(50, true, h.screen, true, 150)
		&& !h.kbdChanged && h.kbd == 150 && h.state.kbd_bias == 110);
	CHECK(!h.Step(50, true, h.screen, true, 150) && h.kbd == 150);

	// Moving into bright light (>= 65 lux) must turn the backlight OFF even
	// with a positive kbd_bias.
	for (int i = 0; i < 12; i++)
		h.Step(200, true, h.screen, true, i == 0 ? 150 : h.kbd);
	CHECK(h.kbd == 0);

	// At 20 lux (base 110), user sets 0: must stay OFF even in darker light.
	ControllerHarness off;
	CHECK(off.Step(20, true, 0.30f, true, 0) && off.kbd == 110);
	CHECK(!off.Step(20, true, off.screen, true, 0)
		&& !off.kbdChanged && off.kbd == 0 && off.state.kbd_manual_off);
	for (int i = 0; i < 12; i++)
		off.Step(0, true, off.screen, true, 0);
	CHECK(off.kbd == 0);
}


static void
test_controller_manual_screen_extreme_bias()
{
	// 0 lux, user dims to 5%: keeps 5% instead of snapping up to 15%.
	ControllerHarness dark;
	CHECK(dark.Step(0, true, 0.50f, false, 0));
	CHECK_NEAR(dark.screen, 0.15f, 0.005f);
	CHECK(!dark.Step(0, true, 0.05f, false, 0) && !dark.screenChanged);
	CHECK_NEAR(dark.state.user_bias, -0.10f, 0.005f);
	CHECK(!dark.Step(0, true, 0.05f, false, 0));
	CHECK_NEAR(dark.screen, 0.05f, 0.005f);

	// 2000 lux (base 1.00), user dims to 30% (bias -0.70): keeps 30% in bright
	// light and clamps at the 5% visible floor (never 0%) if the room goes dark.
	ControllerHarness bright;
	CHECK(bright.Step(2000, true, 0.50f, false, 0));
	CHECK_NEAR(bright.screen, 1.00f, 0.005f);
	CHECK(!bright.Step(2000, true, 0.30f, false, 0) && !bright.screenChanged);
	CHECK_NEAR(bright.state.user_bias, -0.70f, 0.005f);
	for (int i = 0; i < 20; i++)
		bright.Step(0, true, bright.screen, false, 0);
	CHECK_NEAR(bright.screen, 0.05f, 0.005f);

	// 30 lux (base 0.40), user sets 100% (bias +0.60): stays 100%.
	ControllerHarness max;
	max.Step(30, true, 0.50f, false, 0);
	CHECK(!max.Step(30, true, 1.00f, false, 0) && !max.screenChanged);
	CHECK_NEAR(max.state.user_bias, 0.60f, 0.005f);
	CHECK_NEAR(max.screen, 1.00f, 0.005f);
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
	RUN_TEST(test_controller_manual_screen_extreme_bias);

	printf("AutoBrightnessTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
