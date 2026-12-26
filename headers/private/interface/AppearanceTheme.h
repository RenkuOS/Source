/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Single source of truth for RenkuOS semantic Light/Dark/Auto palettes,
 * curated WCAG 2.1 AA accent presets, contrast calculations, and Auto
 * schedule evaluation. Pure C++98 header safe for both x86_64 and x86_gcc2h.
 */
#ifndef _APPEARANCE_THEME_H
#define _APPEARANCE_THEME_H

#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef APPEARANCE_THEME_HOST_TEST
#include <InterfaceDefs.h>
#include <ServerReadOnlyMemory.h>
#endif

namespace BPrivate {
namespace AppearanceTheme {

enum {
	kAppearanceMaskMode		= 0x01,
	kAppearanceMaskAccent	= 0x02,
	kAppearanceMaskSchedule	= 0x04,
	kAppearanceMaskAll		= 0x07
};

struct AccentPreset {
	const char*	name;
	rgb_color	color;
};

static const int32 kAccentPresetCount = 5;
static const AccentPreset kAccentPresets[kAccentPresetCount] = {
	{ "Renku Blue",	{ 51, 102, 152, 255 } },	// #336698
	{ "Amber",		{ 154, 91, 0, 255 } },		// #9A5B00
	{ "Forest",		{ 45, 110, 66, 255 } },		// #2D6E42
	{ "Graphite",	{ 82, 92, 102, 255 } },		// #525C66
	{ "Plum",		{ 115, 70, 145, 255 } }		// #734691
};

static inline rgb_color DefaultAccent() { return kAccentPresets[0].color; }

static inline bool ColorsMatchRGB(rgb_color a, rgb_color b)
{
	return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

static inline int32 FindAccentPresetIndex(rgb_color color)
{
	for (int32 i = 0; i < kAccentPresetCount; ++i) {
		if (ColorsMatchRGB(kAccentPresets[i].color, color))
			return i;
	}
	return -1;
}

static inline appearance_schedule DefaultSchedule()
	{ appearance_schedule s = { 19, 7 }; return s; }

static inline bool SchedulesEqual(const appearance_schedule& a,
	const appearance_schedule& b)
{
	return a.dark_start_hour == b.dark_start_hour
		&& a.dark_end_hour == b.dark_end_hour;
}

static inline void FormatScheduleHour(uint8 hour, char* buffer,
	size_t bufferSize)
{
	if (buffer == NULL || bufferSize == 0)
		return;
	snprintf(buffer, bufferSize, "%02u:00", (unsigned)(hour % 24));
}

static inline bool IsValidMode(appearance_mode mode)
{
	return mode == B_APPEARANCE_LIGHT || mode == B_APPEARANCE_DARK
		|| mode == B_APPEARANCE_AUTO;
}

static inline bool IsValidSchedule(const appearance_schedule& s)
{
	return s.dark_start_hour < 24 && s.dark_end_hour < 24;
}

static inline bool IsValidAppearanceSettings(uint32 mask,
	appearance_mode mode, const appearance_schedule& s)
{
	return mask != 0 && (mask & ~kAppearanceMaskAll) == 0
		&& ((mask & kAppearanceMaskMode) == 0 || IsValidMode(mode))
		&& ((mask & kAppearanceMaskSchedule) == 0 || IsValidSchedule(s));
}

static inline bool IsDarkAtHour(const appearance_schedule& s, uint8 localHour)
{
	uint8 hour = (uint8)(localHour % 24);
	uint8 start = (uint8)(s.dark_start_hour % 24);
	uint8 end = (uint8)(s.dark_end_hour % 24);
	if (start == end)
		return false;
	return start > end ? (hour >= start || hour < end)
		: (hour >= start && hour < end);
}

static inline bool ResolveEffectiveDark(appearance_mode mode,
	const appearance_schedule& s, uint8 localHour)
{
	return mode == B_APPEARANCE_DARK
		|| (mode == B_APPEARANCE_AUTO && IsDarkAtHour(s, localHour));
}

/*!	Returns seconds from (localHour:localMinute:localSecond) until the next
	Light<->Dark schedule transition, or 0 if start == end.
*/
static inline int32 SecondsUntilNextTransition(const appearance_schedule& s,
	int32 localHour, int32 localMinute, int32 localSecond)
{
	int32 start = (int32)(s.dark_start_hour % 24);
	int32 end = (int32)(s.dark_end_hour % 24);
	if (start == end)
		return 0;

	int32 hour = ((localHour % 24) + 24) % 24;
	int32 minute = ((localMinute % 60) + 60) % 60;
	int32 second = ((localSecond % 60) + 60) % 60;
	int32 nowSec = hour * 3600 + minute * 60 + second;
	int32 daySec = 24 * 3600;

	int32 toStart = start * 3600 - nowSec;
	if (toStart <= 0)
		toStart += daySec;
	int32 toEnd = end * 3600 - nowSec;
	if (toEnd <= 0)
		toEnd += daySec;

	return toStart < toEnd ? toStart : toEnd;
}

static const int32 kAutoSchedulerMaxSleepSeconds = 3600;

/*!	Computes the scheduler wait duration in microseconds for `mode` and `s` at
	local time (hour:minute:second). Returns -1 (block indefinitely) when Auto
	mode is inactive or start == end. Otherwise wakes 1 second past the next
	transition boundary, capped at 1 hour for DST/timezone/NTP clock jumps.
*/
static inline int64 AutoSchedulerWaitMicroseconds(appearance_mode mode,
	const appearance_schedule& s, int32 localHour, int32 localMinute,
	int32 localSecond)
{
	if (mode != B_APPEARANCE_AUTO)
		return -1;

	int32 secUntil = SecondsUntilNextTransition(s, localHour, localMinute,
		localSecond);
	if (secUntil <= 0)
		return -1;

	int32 sleepSec = secUntil + 1;
	if (sleepSec > kAutoSchedulerMaxSleepSeconds)
		sleepSec = kAutoSchedulerMaxSleepSeconds;

	return (int64)sleepSec * (int64)1000000;
}

static inline double _LinearizeChannel(uint8 channel)
{
	double s = (double)channel / 255.0;
	return s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
}

static inline double RelativeLuminance(rgb_color c)
{
	return 0.2126 * _LinearizeChannel(c.red)
		+ 0.7152 * _LinearizeChannel(c.green)
		+ 0.0722 * _LinearizeChannel(c.blue);
}

static inline double ContrastRatio(rgb_color fg, rgb_color bg)
{
	double l1 = RelativeLuminance(fg);
	double l2 = RelativeLuminance(bg);
	return ((l1 >= l2 ? l1 : l2) + 0.05) / ((l1 >= l2 ? l2 : l1) + 0.05);
}

static inline rgb_color ContrastingTextFor(rgb_color bg)
{
	const rgb_color white = { 255, 255, 255, 255 };
	const rgb_color black = { 0, 0, 0, 255 };
	return ContrastRatio(white, bg) >= ContrastRatio(black, bg) ? white : black;
}

static const rgb_color kCuratedLightColors[kColorWhichCount] = {
	{ 216, 216, 216, 255 }, { 216, 216, 216, 255 },	// 1:PANEL_BG, 2:MENU_BG
	{ 255, 203, 0, 255 },   { 0, 0, 229, 255 },		// 3:WIN_TAB, 4:KBD_NAV
	{ 51, 102, 152, 255 },  { 153, 153, 153, 255 },	// 5:DESKTOP, 6:MENU_SEL_BG
	{ 0, 0, 0, 255 },       { 0, 0, 0, 255 },		// 7:MENU_TXT, 8:MENU_SEL_TXT
	{ 0, 0, 0, 255 },       { 0, 0, 0, 255 },		// 9:MENU_BDR, 10:PANEL_TXT
	{ 255, 255, 255, 255 }, { 0, 0, 0, 255 },		// 11:DOC_BG, 12:DOC_TXT
	{ 222, 222, 222, 255 }, { 0, 0, 0, 255 },		// 13:CTRL_BG, 14:CTRL_TXT
	{ 172, 172, 172, 255 }, { 102, 152, 203, 255 },	// 15:CTRL_BDR, 16:CTRL_HI
	{ 0, 0, 0, 255 },       { 255, 255, 255, 255 },	// 17:NAV_PULSE, 18:SHINE
	{ 0, 0, 0, 255 },       { 255, 255, 216, 255 },	// 19:SHADOW, 20:TIP_BG
	{ 0, 0, 0, 255 },       { 0, 0, 0, 255 },		// 21:TIP_TXT, 22:WIN_TXT
	{ 232, 232, 232, 255 }, { 80, 80, 80, 255 },	// 23:INACT_TAB, 24:INACT_TXT
	{ 224, 224, 224, 255 }, { 232, 232, 232, 255 },	// 25:WIN_BDR, 26:INACT_BDR
	{ 27, 82, 140, 255 },   { 255, 255, 255, 255 },	// 27:CTRL_MARK, 28:LIST_BG
	{ 190, 190, 190, 255 }, { 0, 0, 0, 255 },		// 29:LIST_SEL, 30:LIST_TXT
	{ 0, 0, 0, 255 },       { 216, 216, 216, 255 },	// 31:LIST_SEL_T, 32:SCROLL
	{ 51, 102, 187, 255 },  { 102, 152, 203, 255 },	// 33:LINK, 34:LINK_HOV
	{ 145, 112, 155, 255 }, { 121, 142, 203, 255 },	// 35:LINK_VIS, 36:LINK_ACT
	{ 50, 150, 255, 255 },  { 46, 204, 64, 255 },	// 37:STATUS, 100:SUCCESS
	{ 255, 65, 54, 255 },   { 0, 0, 0, 0 }			// 101:FAILURE, end
};

static const rgb_color kCuratedDarkColors[kColorWhichCount] = {
	{ 43, 43, 43, 255 },    { 34, 34, 34, 255 },	// 1:PANEL_BG, 2:MENU_BG
	{ 51, 102, 152, 255 },  { 51, 102, 152, 255 },	// 3:WIN_TAB, 4:KBD_NAV
	{ 51, 102, 152, 255 },  { 51, 102, 152, 255 },	// 5:DESKTOP, 6:MENU_SEL_BG
	{ 236, 236, 236, 255 }, { 255, 255, 255, 255 },	// 7:MENU_TXT, 8:MENU_SEL_TXT
	{ 24, 24, 24, 255 },    { 236, 236, 236, 255 },	// 9:MENU_BDR, 10:PANEL_TXT
	{ 30, 30, 30, 255 },    { 236, 236, 236, 255 },	// 11:DOC_BG, 12:DOC_TXT
	{ 60, 60, 60, 255 },    { 240, 240, 240, 255 },	// 13:CTRL_BG, 14:CTRL_TXT
	{ 90, 90, 90, 255 },    { 51, 102, 152, 255 },	// 15:CTRL_BDR, 16:CTRL_HI
	{ 108, 166, 232, 255 }, { 96, 96, 96, 255 },	// 17:NAV_PULSE, 18:SHINE
	{ 16, 16, 16, 255 },    { 54, 54, 58, 255 },	// 19:SHADOW, 20:TIP_BG
	{ 242, 242, 242, 255 }, { 255, 255, 255, 255 },	// 21:TIP_TXT, 22:WIN_TXT
	{ 58, 58, 58, 255 },    { 184, 184, 184, 255 },	// 23:INACT_TAB, 24:INACT_TXT
	{ 51, 102, 152, 255 },  { 58, 58, 58, 255 },	// 25:WIN_BDR, 26:INACT_BDR
	{ 51, 102, 152, 255 },  { 30, 30, 30, 255 },	// 27:CTRL_MARK, 28:LIST_BG
	{ 51, 102, 152, 255 },  { 236, 236, 236, 255 },	// 29:LIST_SEL, 30:LIST_TXT
	{ 255, 255, 255, 255 }, { 78, 78, 78, 255 },	// 31:LIST_SEL_T, 32:SCROLL
	{ 108, 166, 232, 255 }, { 140, 190, 245, 255 },	// 33:LINK, 34:LINK_HOV
	{ 180, 146, 212, 255 }, { 121, 178, 240, 255 },	// 35:LINK_VIS, 36:LINK_ACT
	{ 51, 102, 152, 255 },  { 74, 222, 128, 255 },	// 37:STATUS, 100:SUCCESS
	{ 248, 113, 113, 255 }, { 0, 0, 0, 0 }			// 101:FAILURE, end
};

static inline void _SetSlot(rgb_color outColors[kColorWhichCount],
	color_which which, rgb_color color)
{
	int32 idx = color_which_to_index(which);
	if (idx >= 0 && idx < kColorWhichCount)
		outColors[idx] = color;
}

/*!	Builds the full curated Light or Dark system palette derived from `accent`.
	Light Mode preserves Haiku's #FFCB00 golden window tab while tinting
	controls/highlights; Dark Mode also tints active tabs and selections.
*/
static inline void BuildPalette(bool dark, rgb_color accent,
	rgb_color outColors[kColorWhichCount])
{
	accent.alpha = 255;
	const rgb_color* base = dark ? kCuratedDarkColors : kCuratedLightColors;
	for (int32 i = 0; i < kColorWhichCount; ++i)
		outColors[i] = base[i];

	if (!dark && ColorsMatchRGB(accent, DefaultAccent()))
		return;

	_SetSlot(outColors, B_CONTROL_HIGHLIGHT_COLOR, accent);
	_SetSlot(outColors, B_KEYBOARD_NAVIGATION_COLOR, accent);
	_SetSlot(outColors, B_STATUS_BAR_COLOR, accent);

	if (dark) {
		rgb_color onAccent = ContrastingTextFor(accent);
		_SetSlot(outColors, B_CONTROL_MARK_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_TAB_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_BORDER_COLOR, accent);
		_SetSlot(outColors, B_WINDOW_TEXT_COLOR, onAccent);
		_SetSlot(outColors, B_LIST_SELECTED_BACKGROUND_COLOR, accent);
		_SetSlot(outColors, B_LIST_SELECTED_ITEM_TEXT_COLOR, onAccent);
		_SetSlot(outColors, B_MENU_SELECTED_BACKGROUND_COLOR, accent);
		_SetSlot(outColors, B_MENU_SELECTED_ITEM_TEXT_COLOR, onAccent);
	} else {
		_SetSlot(outColors, B_CONTROL_MARK_COLOR,
			tint_color(accent, B_DARKEN_2_TINT));
	}
}

}	// namespace AppearanceTheme
}	// namespace BPrivate

#endif	// _APPEARANCE_THEME_H
