/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host- and target-runnable C++98 unit tests for Night Shift display color
 * temperature gamma LUT generation and live app_server IPC round-trip.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef NIGHT_SHIFT_HOST_TEST
#include <stdint.h>
#else
#include <Application.h>
#include <InterfaceDefs.h>
#endif

#include <color_management.h>

static int sFailures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg); \
		++sFailures; \
	} \
} while (0)


static void
test_temperature_lut_math()
{
	uint16_t r[256], g[256], b[256];

	CHECK(!color_build_temperature_lut_256(3800, NULL, g, b),
		"NULL red channel rejected");
	CHECK(color_build_temperature_lut_256(6500, r, g, b),
		"6500K builds cleanly");
	CHECK(color_gamma_lut_args_valid(r, g, b, 256),
		"6500K LUT passes accelerant validation");

	for (uint32_t i = 0; i < 256; ++i) {
		uint16_t expected = (uint16_t)(i * 257U);
		CHECK(r[i] == expected && g[i] == expected && b[i] == expected,
			"6500K produces exact 16-bit identity ramp");
	}

	uint16_t r38[256], g38[256], b38[256];
	CHECK(color_build_temperature_lut_256(3800, r38, g38, b38),
		"3800K default Night Shift builds cleanly");
	CHECK(r38[255] == 65535, "3800K preserves full red whitepoint");
	CHECK(g38[255] < 60000 && g38[255] > 45000, "3800K gently warms green");
	CHECK(b38[255] < 42000 && b38[255] > 30000, "3800K attenuates blue");
	CHECK(r38[0] == 0 && g38[0] == 0 && b38[0] == 0,
		"3800K preserves zero black point");

	for (uint32_t i = 1; i < 256; ++i) {
		CHECK(r38[i] >= r38[i - 1], "red channel monotonic");
		CHECK(g38[i] >= g38[i - 1], "green channel monotonic");
		CHECK(b38[i] >= b38[i - 1], "blue channel monotonic");
	}

	// Clamping & monotonic warmth across kelvin range
	uint16_t rLo[256], gLo[256], bLo[256];
	uint16_t rBelow[256], gBelow[256], bBelow[256];
	CHECK(color_build_temperature_lut_256(2000, rLo, gLo, bLo),
		"2000K builds cleanly");
	CHECK(color_build_temperature_lut_256(500, rBelow, gBelow, bBelow),
		"below-min kelvin clamps cleanly");
	CHECK(bLo[255] == bBelow[255] && gLo[255] == gBelow[255],
		"below-min kelvin matches 2000K");
	CHECK(bLo[255] < b38[255] && gLo[255] < g38[255],
		"2000K is warmer than 3800K");

	uint16_t rHi[256], gHi[256], bHi[256];
	CHECK(color_build_temperature_lut_256(9000, rHi, gHi, bHi),
		"above-max kelvin clamps cleanly");
	CHECK(bHi[255] == 65535 && gHi[255] == 65535,
		"above-max kelvin clamps to 6500K identity");
}


#ifndef NIGHT_SHIFT_HOST_TEST
static void
test_no_app_and_live_ipc(bool runLive)
{
	// No BApplication safety
	CHECK(!ui_night_shift_enabled(),
		"ui_night_shift_enabled without BApplication returns false");
	CHECK(ui_night_shift_kelvin() == RENKU_NIGHT_SHIFT_DEFAULT_KELVIN,
		"ui_night_shift_kelvin without BApplication returns default");
	CHECK(set_ui_night_shift(true, 3800) == B_NO_INIT,
		"set_ui_night_shift without BApplication returns B_NO_INIT");
	CHECK(set_ui_night_shift(false) == B_NO_INIT,
		"set_ui_night_shift(false) default kelvin=0 accepted before IPC");
	CHECK(set_ui_night_shift(true, 1000) == B_BAD_VALUE,
		"invalid low kelvin rejected before IPC");
	CHECK(set_ui_night_shift(true, 9000) == B_BAD_VALUE,
		"invalid high kelvin rejected before IPC");

	if (!runLive)
		return;

	BApplication app("application/x-vnd.Renku-NightShiftTest");
	bool origEnabled = ui_night_shift_enabled();
	uint32 origKelvin = ui_night_shift_kelvin();

	status_t st = set_ui_night_shift(true, 3400);
	if (st != B_OK) {
		fprintf(stderr, "SKIP live IPC test: app_server returned %s\n",
			strerror(st));
		return;
	}
	CHECK(ui_night_shift_enabled(), "live night shift enabled == true");
	CHECK(ui_night_shift_kelvin() == 3400, "live night shift kelvin == 3400");

	// Calling set_ui_night_shift(false) without explicit kelvin preserves 3400K
	CHECK(set_ui_night_shift(false) == B_OK,
		"live disable night shift with default kelvin succeeds");
	CHECK(!ui_night_shift_enabled(), "live night shift enabled == false");
	CHECK(ui_night_shift_kelvin() == 3400,
		"live disable without kelvin preserves stored 3400K");

	CHECK(set_ui_night_shift(false, 4200) == B_OK,
		"live disable night shift with explicit kelvin succeeds");
	CHECK(!ui_night_shift_enabled(), "live night shift enabled == false");
	CHECK(ui_night_shift_kelvin() == 4200,
		"live kelvin persisted even while disabled");

	CHECK(set_ui_night_shift(true, 1500) == B_BAD_VALUE,
		"live out-of-range kelvin rejected");

	set_ui_night_shift(origEnabled, origKelvin);
}
#endif


int
main(int argc, char** argv)
{
	test_temperature_lut_math();

#ifndef NIGHT_SHIFT_HOST_TEST
	bool runLive = (argc > 1 && strcmp(argv[1], "--live") == 0);
	test_no_app_and_live_ipc(runLive);
#else
	(void)argc;
	(void)argv;
#endif

	if (sFailures != 0) {
		fprintf(stderr, "NightShiftTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("NightShiftTest: ALL PASSED\n");
	return 0;
}
