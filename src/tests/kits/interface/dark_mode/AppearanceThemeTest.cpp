/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host- and target-runnable C++98 tests for Light/Dark/Auto palettes, WCAG
 * 2.1 AA contrast across accents, schedule math, no-BApplication & live IPC.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef APPEARANCE_THEME_HOST_TEST
#include <stdint.h>
typedef int32_t int32; typedef int64_t int64; typedef uint8_t uint8; typedef uint32_t uint32; typedef int32 status_t;
enum { B_OK = 0, B_BAD_VALUE = -2147483643 };
struct rgb_color { uint8 red, green, blue, alpha; };
static inline bool operator==(const rgb_color& a, const rgb_color& b)
	{ return memcmp(&a, &b, sizeof(rgb_color)) == 0; }
enum color_which {
	B_NO_COLOR = 0, B_PANEL_BACKGROUND_COLOR = 1, B_MENU_BACKGROUND_COLOR = 2,
	B_WINDOW_TAB_COLOR = 3, B_KEYBOARD_NAVIGATION_COLOR = 4, B_MENU_SELECTED_BACKGROUND_COLOR = 6,
	B_MENU_ITEM_TEXT_COLOR = 7, B_MENU_SELECTED_ITEM_TEXT_COLOR = 8, B_PANEL_TEXT_COLOR = 10,
	B_DOCUMENT_BACKGROUND_COLOR = 11, B_DOCUMENT_TEXT_COLOR = 12, B_CONTROL_BACKGROUND_COLOR = 13,
	B_CONTROL_TEXT_COLOR = 14, B_CONTROL_HIGHLIGHT_COLOR = 16, B_TOOL_TIP_BACKGROUND_COLOR = 20,
	B_TOOL_TIP_TEXT_COLOR = 21, B_WINDOW_TEXT_COLOR = 22, B_WINDOW_BORDER_COLOR = 25,
	B_CONTROL_MARK_COLOR = 27, B_LIST_BACKGROUND_COLOR = 28, B_LIST_SELECTED_BACKGROUND_COLOR = 29,
	B_LIST_ITEM_TEXT_COLOR = 30, B_LIST_SELECTED_ITEM_TEXT_COLOR = 31, B_STATUS_BAR_COLOR = 37,
	B_SUCCESS_COLOR = 100, B_FAILURE_COLOR = 101
};
enum appearance_mode { B_APPEARANCE_LIGHT = 0, B_APPEARANCE_DARK = 1, B_APPEARANCE_AUTO = 2 };
struct appearance_schedule { uint8 dark_start_hour, dark_end_hour; };
static const int32 kColorWhichCount = 40;
static const float B_DARKEN_2_TINT = 1.295f;
static inline int32 color_which_to_index(color_which w)
	{ return (w >= 1 && w <= 37) ? (int32)w - 1 : (w == B_SUCCESS_COLOR ? 37 : (w == B_FAILURE_COLOR ? 38 : -1)); }
static inline rgb_color tint_color(rgb_color c, float t)
{
	rgb_color r = { (uint8)(t < 1.0f ? 255.0f - (255.0f - c.red) * t : c.red * (2.0f - t)),
		(uint8)(t < 1.0f ? 255.0f - (255.0f - c.green) * t : c.green * (2.0f - t)),
		(uint8)(t < 1.0f ? 255.0f - (255.0f - c.blue) * t : c.blue * (2.0f - t)), c.alpha };
	return r;
}
#else
#include <Application.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <ServerReadOnlyMemory.h>
#endif
#include <AppearanceTheme.h>

static int sFailures = 0;
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, m); ++sFailures; } } while (0)
static rgb_color color_at(const rgb_color pal[kColorWhichCount], color_which w)
	{ int32 i = color_which_to_index(w); CHECK(i >= 0 && i < kColorWhichCount, "idx"); return pal[i]; }

static void
test_palettes_and_wcag_contrast()
{
	using namespace BPrivate::AppearanceTheme;
	CHECK(kAccentPresetCount == 5, "five accent presets");
	const rgb_color gold = { 255, 203, 0, 255 }, dPanel = { 43, 43, 43, 255 },
		dDoc = { 30, 30, 30, 255 }, white = { 255, 255, 255, 255 };
	static const struct { color_which fg, bg; double minRatio; } kPairs[] = {
		{ B_PANEL_TEXT_COLOR, B_PANEL_BACKGROUND_COLOR, 7.0 },
		{ B_DOCUMENT_TEXT_COLOR, B_DOCUMENT_BACKGROUND_COLOR, 7.0 },
		{ B_CONTROL_TEXT_COLOR, B_CONTROL_BACKGROUND_COLOR, 4.5 },
		{ B_MENU_ITEM_TEXT_COLOR, B_MENU_BACKGROUND_COLOR, 7.0 },
		{ B_LIST_ITEM_TEXT_COLOR, B_LIST_BACKGROUND_COLOR, 7.0 },
		{ B_WINDOW_TEXT_COLOR, B_WINDOW_TAB_COLOR, 4.5 },
		{ B_LIST_SELECTED_ITEM_TEXT_COLOR, B_LIST_SELECTED_BACKGROUND_COLOR, 4.5 },
		{ B_MENU_SELECTED_ITEM_TEXT_COLOR, B_MENU_SELECTED_BACKGROUND_COLOR, 4.5 },
		{ B_TOOL_TIP_TEXT_COLOR, B_TOOL_TIP_BACKGROUND_COLOR, 4.5 }
	};
	for (int32 p = 0; p < kAccentPresetCount; ++p) {
		const rgb_color accent = kAccentPresets[p].color;
		CHECK(ContrastRatio(white, accent) >= 4.5, "accent WCAG AA vs white");
		for (int d = 0; d < 2; ++d) {
			rgb_color pal[kColorWhichCount];
			BuildPalette(d == 1, accent, pal);
			if (d == 0) {
				CHECK(color_at(pal, B_WINDOW_TAB_COLOR) == gold,
					"light gold tab");
				if (p == 0) {
					for (int32 i = 0; i < kColorWhichCount - 1; ++i) {
						CHECK(pal[i] == kCuratedLightColors[i],
							"default light idempotent with kCuratedLightColors");
					}
				} else {
					CHECK(color_at(pal, B_CONTROL_HIGHLIGHT_COLOR) == accent
						&& color_at(pal, B_STATUS_BAR_COLOR) == accent,
						"light non-default accent");
				}
			} else {
				CHECK(color_at(pal, B_PANEL_BACKGROUND_COLOR) == dPanel
					&& color_at(pal, B_DOCUMENT_BACKGROUND_COLOR) == dDoc
					&& color_at(pal, B_LIST_BACKGROUND_COLOR) == dDoc
					&& color_at(pal, B_WINDOW_TAB_COLOR) == accent
					&& color_at(pal, B_LIST_SELECTED_BACKGROUND_COLOR) == accent, "dark surfaces + accent");
			}
			for (size_t k = 0; k < sizeof(kPairs) / sizeof(kPairs[0]); ++k)
				CHECK(ContrastRatio(color_at(pal, kPairs[k].fg), color_at(pal, kPairs[k].bg)) >= kPairs[k].minRatio, "contrast");
		}
	}
}

static void
test_schedule_and_modes()
{
	using namespace BPrivate::AppearanceTheme;
	appearance_schedule overnight = DefaultSchedule(), daytime = { 8, 18 }, empty = { 12, 12 }, bad = { 24, 7 };
	CHECK(overnight.dark_start_hour == 19 && overnight.dark_end_hour == 7
		&& IsValidSchedule(overnight) && !IsValidSchedule(bad)
		&& IsValidMode(B_APPEARANCE_LIGHT) && IsValidMode(B_APPEARANCE_DARK)
		&& IsValidMode(B_APPEARANCE_AUTO) && !IsValidMode((appearance_mode)99)
		&& !IsValidAppearanceSettings(0, B_APPEARANCE_LIGHT, overnight)
		&& !IsValidAppearanceSettings(0x80, B_APPEARANCE_LIGHT, overnight), "validation");
	const uint8 darkH[] = { 19, 23, 0, 6 }, lightH[] = { 7, 12, 18 };
	for (size_t i = 0; i < sizeof(darkH); ++i) CHECK(IsDarkAtHour(overnight, darkH[i]), "dark");
	for (size_t i = 0; i < sizeof(lightH); ++i) CHECK(!IsDarkAtHour(overnight, lightH[i]), "light");
	CHECK(!IsDarkAtHour(daytime, 7) && IsDarkAtHour(daytime, 8) && IsDarkAtHour(daytime, 17)
		&& !IsDarkAtHour(daytime, 18) && !IsDarkAtHour(empty, 12) && !IsDarkAtHour(empty, 0), "bounds");
	CHECK(!ResolveEffectiveDark(B_APPEARANCE_LIGHT, overnight, 22)
		&& ResolveEffectiveDark(B_APPEARANCE_DARK, overnight, 12)
		&& ResolveEffectiveDark(B_APPEARANCE_AUTO, overnight, 22)
		&& !ResolveEffectiveDark(B_APPEARANCE_AUTO, overnight, 12), "effective dark");

	// Preset lookup, schedule equality, and HH:00 formatting for Appearance UI
	for (int32 p = 0; p < kAccentPresetCount; ++p) {
		rgb_color noAlpha = kAccentPresets[p].color;
		noAlpha.alpha = 0;
		CHECK(FindAccentPresetIndex(kAccentPresets[p].color) == p
			&& FindAccentPresetIndex(noAlpha) == p, "preset lookup");
	}
	const rgb_color customAccent = { 12, 34, 56, 255 };
	appearance_schedule sameAsDefault = { 19, 7 };
	CHECK(FindAccentPresetIndex(customAccent) == -1
		&& SchedulesEqual(overnight, sameAsDefault)
		&& !SchedulesEqual(overnight, daytime), "custom preset & schedule eq");

	static const struct { uint8 h; const char* s; } kHours[] = {
		{ 0, "00:00" }, { 7, "07:00" }, { 19, "19:00" }, { 23, "23:00" }
	};
	for (size_t i = 0; i < sizeof(kHours) / sizeof(kHours[0]); ++i) {
		char buf[8];
		FormatScheduleHour(kHours[i].h, buf, sizeof(buf));
		CHECK(strcmp(buf, kHours[i].s) == 0, "format schedule hour");
	}

	// Transition timing and Auto scheduler wait durations
	CHECK(SecondsUntilNextTransition(overnight, 18, 30, 0) == 1800
		&& SecondsUntilNextTransition(overnight, 23, 59, 30) == 7 * 3600 + 30
		&& SecondsUntilNextTransition(overnight, 6, 59, 59) == 1
		&& SecondsUntilNextTransition(overnight, 19, 0, 0) == 12 * 3600
		&& SecondsUntilNextTransition(empty, 10, 0, 0) == 0,
		"next transition seconds");
	CHECK(AutoSchedulerWaitMicroseconds(B_APPEARANCE_LIGHT, overnight, 18, 59, 59) == -1
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_DARK, overnight, 6, 59, 59) == -1
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, empty, 10, 0, 0) == -1
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 18, 59, 59) == 2000000LL
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 6, 59, 50) == 11000000LL
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 18, 55, 0) == 301000000LL
		&& AutoSchedulerWaitMicroseconds(B_APPEARANCE_AUTO, overnight, 12, 0, 0)
			== (int64)kAutoSchedulerMaxSleepSeconds * 1000000LL,
		"auto scheduler wait microseconds");
}

#ifndef APPEARANCE_THEME_HOST_TEST
static void
test_no_app_safety()
{
	appearance_schedule bad = { 25, 7 };
	CHECK(set_ui_appearance_mode(B_APPEARANCE_DARK) == B_NO_INIT
		&& set_ui_appearance_mode((appearance_mode)99) == B_BAD_VALUE
		&& set_ui_appearance_schedule(bad) == B_BAD_VALUE && get_ui_appearance_schedule(NULL) == B_BAD_VALUE
		&& ui_appearance_mode() == B_APPEARANCE_LIGHT
		&& ui_accent_color() == BPrivate::AppearanceTheme::DefaultAccent(), "no-app safety");
}

static void
test_live_app_server_roundtrip()
{
	using namespace BPrivate::AppearanceTheme;
	BApplication app("application/x-vnd.Renku-AppearanceThemeTest");
	appearance_mode origMode = ui_appearance_mode(); rgb_color origAccent = ui_accent_color();
	appearance_schedule origSched = DefaultSchedule();
	if (get_ui_appearance_schedule(&origSched) != B_OK) return;
	BMessage origColors;
	for (int32 i = 0; i < kColorWhichCount; ++i) {
		color_which w = index_to_color_which(i);
		const char* n = color_which_to_index(w) >= 0 ? ui_color_name(w) : NULL;
		if (n != NULL) origColors.AddColor(n, ui_color(w));
	}
	const rgb_color forest = kAccentPresets[2].color, gold = { 255, 203, 0, 255 };
	appearance_schedule custom = { 20, 6 }, readBack = { 0, 0 }, bad = { 24, 6 };
	CHECK(set_ui_appearance_mode(B_APPEARANCE_DARK) == B_OK && ui_appearance_mode() == B_APPEARANCE_DARK
		&& ui_is_dark(), "live DARK");
	CHECK(set_ui_accent_color(forest) == B_OK && ui_accent_color() == forest
		&& ui_color(B_WINDOW_TAB_COLOR) == forest && ui_color(B_LIST_SELECTED_BACKGROUND_COLOR) == forest, "accent");
	CHECK(set_ui_appearance_mode(B_APPEARANCE_LIGHT) == B_OK && ui_appearance_mode() == B_APPEARANCE_LIGHT
		&& !ui_is_dark() && ui_color(B_WINDOW_TAB_COLOR) == gold
		&& ui_color(B_CONTROL_HIGHLIGHT_COLOR) == forest, "live LIGHT");
	CHECK(set_ui_appearance_schedule(custom) == B_OK && get_ui_appearance_schedule(&readBack) == B_OK
		&& readBack.dark_start_hour == 20 && readBack.dark_end_hour == 6, "live schedule");
	CHECK(set_ui_appearance_mode((appearance_mode)99) == B_BAD_VALUE
		&& set_ui_appearance_schedule(bad) == B_BAD_VALUE, "live validation");
	set_ui_appearance_schedule(origSched); set_ui_accent_color(origAccent);
	set_ui_appearance_mode(origMode); set_ui_colors(&origColors);
}
#endif

int main(int argc, char** argv)
{
	test_palettes_and_wcag_contrast();
	test_schedule_and_modes();
#ifndef APPEARANCE_THEME_HOST_TEST
	test_no_app_safety();
	if (argc > 1 && strcmp(argv[1], "--live") == 0)
		test_live_app_server_roundtrip();
	else if (argc >= 3 && strcmp(argv[1], "--apply") == 0) {
		BApplication app("application/x-vnd.Renku-AppearanceThemeTest");
		appearance_mode mode = B_APPEARANCE_LIGHT;
		if (strcmp(argv[2], "dark") == 0)
			mode = B_APPEARANCE_DARK;
		else if (strcmp(argv[2], "auto") == 0)
			mode = B_APPEARANCE_AUTO;
		if (argc >= 4) {
			int idx = atoi(argv[3]);
			if (idx >= 0
				&& idx < BPrivate::AppearanceTheme::kAccentPresetCount) {
				set_ui_accent_color(
					BPrivate::AppearanceTheme::kAccentPresets[idx].color);
			}
		}
		if (set_ui_appearance_mode(mode) != B_OK) {
			fprintf(stderr, "set_ui_appearance_mode failed\n");
			return 1;
		}
		return 0;
	}
#else
	(void)argc; (void)argv;
#endif
	if (sFailures != 0) { fprintf(stderr, "AppearanceThemeTest: %d failure(s)\n", sFailures); return 1; }
	printf("AppearanceThemeTest: ALL PASSED\n");
	return 0;
}
