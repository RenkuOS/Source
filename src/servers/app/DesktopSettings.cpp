/*
 * Copyright 2005-2015, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 *		Axel Dörfler, axeld@pinc-software.de
 *		Andrej Spielmann, <andrej.spielmann@seh.ox.ac.uk>
 *		Joseph Groover <looncraz@looncraz.net>
 */


#include "DesktopSettings.h"
#include "DesktopSettingsPrivate.h"

#include <Autolock.h>
#include <Directory.h>
#include <File.h>
#include <FindDirectory.h>
#include <Path.h>

#include <AppearanceTheme.h>
#include <color_management.h>
#include <DefaultColors.h>
#include <InterfaceDefs.h>
#include <ServerReadOnlyMemory.h>

#include "Desktop.h"
#include "FontCache.h"
#include "FontCacheEntry.h"
#include "GlobalFontManager.h"
#include "GlobalSubpixelSettings.h"
#include "ServerConfig.h"
#include "SystemPalette.h"

#include <algorithm>


float gUIScale = 1.0f;


/*!	Keeps a scale within the supported range. Not std::clamp: x86_gcc2h
	builds this with gcc 2.95. A NaN fails both comparisons and becomes 100%,
	so a client can't put it into the fonts or the settings file.
*/
static float
clamp_ui_scale(float scale)
{
	if (!(scale >= kMinUIScale))
		return kMinUIScale;
	if (scale > kMaxUIScale)
		return kMaxUIScale;
	return scale;
}


/*!	Returns the 100% size of a font size at the current scale, kept to a
	hundredth of a point so that dividing by the scale doesn't leave float
	errors that later scale changes would carry along.
*/
static float
unscaled_size(float size)
{
	return roundf(size / gUIScale * 100) / 100;
}


DesktopSettingsPrivate::DesktopSettingsPrivate(server_read_only_memory* shared)
	:
	fFontSettingsLoadStatus(B_NO_INIT),
	fAppearanceLock("desktop appearance settings"),
	fNightShiftLock("desktop night shift settings"),
	fShared(*shared)
{
	// if the on-disk settings are not complete, the defaults will be kept
	_SetDefaults();
	_Load();
}


DesktopSettingsPrivate::~DesktopSettingsPrivate()
{
}


void
DesktopSettingsPrivate::_SetDefaults()
{
	fPlainFont = *gFontManager->DefaultPlainFont();
	fBoldFont = *gFontManager->DefaultBoldFont();
	fFixedFont = *gFontManager->DefaultFixedFont();
	gUIScale = 1.0f;
	fSystemUIScale = 1.0f;

	fMouseMode = B_NORMAL_MOUSE;
	fFocusFollowsMouseMode = B_NORMAL_FOCUS_FOLLOWS_MOUSE;
	fAcceptFirstClick = true;
	fShowAllDraggers = true;

	// init scrollbar info
	fScrollBarInfo.proportional = true;
	fScrollBarInfo.double_arrows = false;
	fScrollBarInfo.knob = 0;
		// look of the knob (R5: (0, 1, 2), 1 = default)
		// change default = 0 (no knob) in Haiku
	fScrollBarInfo.min_knob_size = 15;

	// init menu info
	strlcpy(fMenuInfo.f_family, fPlainFont.Family(), B_FONT_FAMILY_LENGTH);
	strlcpy(fMenuInfo.f_style, fPlainFont.Style(), B_FONT_STYLE_LENGTH);
	fMenuInfo.font_size = fPlainFont.Size();
	fPlainSize = fPlainFont.Size();
	fBoldSize = fBoldFont.Size();
	fFixedSize = fFixedFont.Size();
	fMenuFontSize = fMenuInfo.font_size;
	fMenuInfo.background_color.set_to(216, 216, 216);

	fMenuInfo.separator = 0;
		// look of the separator (R5: (0, 1, 2), default 0)
	fMenuInfo.click_to_open = true; // always true
	fMenuInfo.triggers_always_shown = false;
	fMenuInfo.zsnake = false;

	fWorkspacesColumns = 2;
	fWorkspacesRows = 2;

	memcpy((void*)&fShared.colormap, SystemColorMap(),
		sizeof(color_map));
	memcpy((void*)fShared.colors, BPrivate::kDefaultColors,
		sizeof(rgb_color) * kColorWhichCount);

	gSubpixelAntialiasing = true;
	fCompositedDesktop = COMPOSITED_DESKTOP_DEFAULT;
	fCompositedShadows = COMPOSITED_SHADOWS_DEFAULT;
	fCompositedRoundedCorners = COMPOSITED_ROUNDED_CORNERS_DEFAULT;
	fCompositedDragTransparency = COMPOSITED_DRAG_TRANSPARENCY_DEFAULT;
	fCompositedWobblyWindows = COMPOSITED_WOBBLY_WINDOWS_DEFAULT;
	fCompositedWobbliness = COMPOSITED_WOBBLINESS_DEFAULT;
	fCompositedGlass = COMPOSITED_GLASS_DEFAULT;
	fCompositedGlassOpacity = COMPOSITED_GLASS_OPACITY_DEFAULT;
	fCompositedLampEffect = COMPOSITED_LAMP_EFFECT_DEFAULT;
	fAppearanceMode = B_APPEARANCE_LIGHT;
	fAccentColor = BPrivate::AppearanceTheme::DefaultAccent();
	fAppearanceSchedule = BPrivate::AppearanceTheme::DefaultSchedule();
	fNightShiftEnabled = false;
	fNightShiftKelvin = RENKU_NIGHT_SHIFT_DEFAULT_KELVIN;
	gDefaultHintingMode = HINTING_MODE_ON;
	gSubpixelAverageWeight = 120;
	gSubpixelOrderingRGB = true;
}


status_t
DesktopSettingsPrivate::_GetPath(BPath& path)
{
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status < B_OK)
		return status;

	status = path.Append("system/app_server");
	if (status < B_OK)
		return status;

	return create_directory(path.Path(), 0755);
}


status_t
DesktopSettingsPrivate::_Load()
{
	// TODO: add support for old app_server_settings file as well

	BPath basePath;
	status_t status = _GetPath(basePath);
	if (status < B_OK)
		return status;

	// read workspaces settings

	BPath path(basePath);
	path.Append("workspaces");

	BFile file;
	status = file.SetTo(path.Path(), B_READ_ONLY);
	if (status == B_OK) {
		BMessage settings;
		status = settings.Unflatten(&file);
		if (status == B_OK) {
			int32 columns;
			int32 rows;
			if (settings.FindInt32("columns", &columns) == B_OK
				&& settings.FindInt32("rows", &rows) == B_OK) {
				_ValidateWorkspacesLayout(columns, rows);
				fWorkspacesColumns = columns;
				fWorkspacesRows = rows;
			}

			int32 i = 0;
			while (i < kMaxWorkspaces && settings.FindMessage("workspace",
					i, &fWorkspaceMessages[i]) == B_OK) {
				i++;
			}
		}
	}

	// read font settings

	float uiScale = 0.0f;
		// font sizes on disk are at 100%, unless "ui scale" is missing
	path = basePath;
	path.Append("fonts");

	status = file.SetTo(path.Path(), B_READ_ONLY);
	if (status == B_OK) {
		BMessage settings;
		status = settings.Unflatten(&file);
		if (status != B_OK) {
			fFontSettingsLoadStatus = status;
		} else if (gFontManager->Lock()) {
			const char* family;
			const char* style;
			float size;

			if (settings.FindString("plain family", &family) == B_OK
				&& settings.FindString("plain style", &style) == B_OK
				&& settings.FindFloat("plain size", &size) == B_OK) {
				FontStyle* fontStyle = gFontManager->GetStyle(family, style);
				fPlainFont.SetStyle(fontStyle);
				fPlainFont.SetSize(size);
			}

			if (settings.FindString("bold family", &family) == B_OK
				&& settings.FindString("bold style", &style) == B_OK
				&& settings.FindFloat("bold size", &size) == B_OK) {
				FontStyle* fontStyle = gFontManager->GetStyle(family, style);
				fBoldFont.SetStyle(fontStyle);
				fBoldFont.SetSize(size);
			}

			if (settings.FindString("fixed family", &family) == B_OK
				&& settings.FindString("fixed style", &style) == B_OK
				&& settings.FindFloat("fixed size", &size) == B_OK) {
				FontStyle* fontStyle = gFontManager->GetStyle(family, style);
				if (fontStyle != NULL && (fontStyle->IsFixedWidth()
						|| fontStyle->IsFullAndHalfFixed()))
					fFixedFont.SetStyle(fontStyle);
				fFixedFont.SetSize(size);
			}

			int32 hinting;
			if (settings.FindInt32("hinting", &hinting) == B_OK)
				gDefaultHintingMode = hinting;

			// a scale that isn't a number counts as missing
			if (settings.FindFloat("ui scale", &uiScale) != B_OK
				|| !(uiScale > 0.0f)) {
				uiScale = 0.0f;
			}

			gFontManager->Unlock();
			fFontSettingsLoadStatus = B_OK;
		} else
			fFontSettingsLoadStatus = EWOULDBLOCK;
	} else
		fFontSettingsLoadStatus = status;

	// read mouse settings

	path = basePath;
	path.Append("mouse");

	status = file.SetTo(path.Path(), B_READ_ONLY);
	if (status == B_OK) {
		BMessage settings;
		status = settings.Unflatten(&file);
		if (status == B_OK) {
			int32 mode;
			if (settings.FindInt32("mode", &mode) == B_OK)
				fMouseMode = (mode_mouse)mode;

			int32 focusFollowsMouseMode;
			if (settings.FindInt32("focus follows mouse mode",
					&focusFollowsMouseMode) == B_OK) {
				fFocusFollowsMouseMode
					= (mode_focus_follows_mouse)focusFollowsMouseMode;
			}

			bool acceptFirstClick;
			if (settings.FindBool("accept first click", &acceptFirstClick)
					== B_OK) {
				fAcceptFirstClick = acceptFirstClick;
			}
		}
	}

	// read appearance settings

	path = basePath;
	path.Append("appearance");

	status = file.SetTo(path.Path(), B_READ_ONLY);
	if (status == B_OK) {
		BMessage settings;
		status = settings.Unflatten(&file);
		if (status == B_OK) {
			// menus
			float fontSize;
			if (settings.FindFloat("font size", &fontSize) == B_OK)
				fMenuInfo.font_size = fontSize;

			const char* fontFamily;
			if (settings.FindString("font family", &fontFamily) == B_OK)
				strlcpy(fMenuInfo.f_family, fontFamily, B_FONT_FAMILY_LENGTH);

			const char* fontStyle;
			if (settings.FindString("font style", &fontStyle) == B_OK)
				strlcpy(fMenuInfo.f_style, fontStyle, B_FONT_STYLE_LENGTH);

			rgb_color bgColor;
			if (settings.FindInt32("bg color", (int32*)&bgColor) == B_OK)
				fMenuInfo.background_color = bgColor;

			int32 separator;
			if (settings.FindInt32("separator", &separator) == B_OK)
				fMenuInfo.separator = separator;

			bool clickToOpen;
			if (settings.FindBool("click to open", &clickToOpen) == B_OK)
				fMenuInfo.click_to_open = clickToOpen;

			bool triggersAlwaysShown;
			if (settings.FindBool("triggers always shown", &triggersAlwaysShown)
					 == B_OK) {
				fMenuInfo.triggers_always_shown = triggersAlwaysShown;
			}

			bool zsnake;
			if (settings.FindBool("zsnake", &zsnake) == B_OK)
				fMenuInfo.zsnake = zsnake;

			// scrollbars
			bool proportional;
			if (settings.FindBool("proportional", &proportional) == B_OK)
				fScrollBarInfo.proportional = proportional;

			bool doubleArrows;
			if (settings.FindBool("double arrows", &doubleArrows) == B_OK)
				fScrollBarInfo.double_arrows = doubleArrows;

			int32 knob;
			if (settings.FindInt32("knob", &knob) == B_OK)
				fScrollBarInfo.knob = knob;

			int32 minKnobSize;
			if (settings.FindInt32("min knob size", &minKnobSize) == B_OK)
				fScrollBarInfo.min_knob_size = minKnobSize;

			// subpixel font rendering
			bool subpix;
			if (settings.FindBool("subpixel antialiasing", &subpix) == B_OK)
				gSubpixelAntialiasing = subpix;

			bool composited;
			if (settings.FindBool("composited desktop", &composited) == B_OK)
				fCompositedDesktop = composited;

			bool shadows;
			if (settings.FindBool("composited shadows", &shadows) == B_OK)
				fCompositedShadows = shadows;

			bool rounded;
			if (settings.FindBool("composited rounded corners", &rounded)
					== B_OK) {
				fCompositedRoundedCorners = rounded;
			}

			bool dragTransparency;
			if (settings.FindBool("composited drag transparency",
					&dragTransparency) == B_OK) {
				fCompositedDragTransparency = dragTransparency;
			}

			bool wobbly;
			if (settings.FindBool("composited wobbly windows", &wobbly)
					== B_OK) {
				fCompositedWobblyWindows = wobbly;
			}

			int8 wobbliness;
			if (settings.FindInt8("composited wobbliness", &wobbliness)
					== B_OK && wobbliness >= 0 && wobbliness <= 100) {
				fCompositedWobbliness = wobbliness;
			}

			int8 glass;
			if (settings.FindInt8("composited glass", &glass) == B_OK
				&& glass >= 0 && glass <= 2) {
				fCompositedGlass = glass;
			}

			int8 glassOpacity;
			if (settings.FindInt8("composited glass opacity", &glassOpacity)
					== B_OK && glassOpacity >= 0 && glassOpacity <= 100) {
				fCompositedGlassOpacity = glassOpacity;
			}

			bool lamp;
			if (settings.FindBool("composited lamp effect", &lamp) == B_OK)
				fCompositedLampEffect = lamp;

			int8 averageWeight;
			if (settings.FindInt8("subpixel average weight", &averageWeight)
					== B_OK) {
				gSubpixelAverageWeight = averageWeight;
			}

			bool subpixelOrdering;
			if (settings.FindBool("subpixel ordering", &subpixelOrdering)
					== B_OK) {
				gSubpixelOrderingRGB = subpixelOrdering;
			}

			const char* controlLook;
			if (settings.FindString("control look", &controlLook) == B_OK) {
				fControlLook = controlLook;
			}

			// colors
			for (int32 i = 0; i < kColorWhichCount; i++) {
				char colorName[12];
				snprintf(colorName, sizeof(colorName), "color%" B_PRId32,
					(int32)index_to_color_which(i));

				if (settings.FindInt32(colorName, (int32*)&fShared.colors[i]) != B_OK) {
					// Set obviously bad value so the Appearance app can detect it
					fShared.colors[i] = B_TRANSPARENT_COLOR;
				}
			}

			// semantic appearance mode, accent color, and Auto schedule
			int32 rawMode;
			if (settings.FindInt32("appearance mode", &rawMode) == B_OK
				&& BPrivate::AppearanceTheme::IsValidMode(
					(appearance_mode)rawMode)) {
				fAppearanceMode = (appearance_mode)rawMode;
			} else {
				const rgb_color bg = UIColor(B_PANEL_BACKGROUND_COLOR);
				const rgb_color fg = UIColor(B_PANEL_TEXT_COLOR);
				if (bg != B_TRANSPARENT_COLOR && fg != B_TRANSPARENT_COLOR
					&& fg.Brightness() > bg.Brightness()) {
					fAppearanceMode = B_APPEARANCE_DARK;
				}
			}

			rgb_color accent;
			if (settings.FindColor("accent color", &accent) == B_OK) {
				accent.alpha = 255;
				fAccentColor = accent;
			}

			appearance_schedule loaded;
			if (settings.FindUInt8("auto dark start", &loaded.dark_start_hour)
					== B_OK
				&& settings.FindUInt8("auto dark end", &loaded.dark_end_hour)
					== B_OK
				&& BPrivate::AppearanceTheme::IsValidSchedule(loaded)) {
				fAppearanceSchedule = loaded;
			}

			bool nightShiftEnabled = false;
			if (settings.FindBool("night shift enabled", &nightShiftEnabled)
					== B_OK) {
				fNightShiftEnabled = nightShiftEnabled;
			}
			uint32 nightShiftKelvin = RENKU_NIGHT_SHIFT_DEFAULT_KELVIN;
			if (settings.FindUInt32("night shift kelvin", &nightShiftKelvin)
					== B_OK
				&& color_night_shift_kelvin_valid(nightShiftKelvin)) {
				fNightShiftKelvin = nightShiftKelvin;
			}
		}
	}

	// read dragger settings

	path = basePath;
	path.Append("dragger");

	status = file.SetTo(path.Path(), B_READ_ONLY);
	if (status == B_OK) {
		BMessage settings;
		status = settings.Unflatten(&file);
		if (status == B_OK) {
			if (settings.FindBool("show", &fShowAllDraggers) != B_OK)
				fShowAllDraggers = true;
		}
	}

	if (uiScale <= 0.0f && fFontSettingsLoadStatus == B_OK) {
		// Settings from before the scale existed: the font size was the scale.
		// Keep the sizes as they are and save them divided by the scale.
		float scale = fPlainFont.Size()
			/ gFontManager->DefaultPlainFont()->Size();
		gUIScale = clamp_ui_scale(roundf(scale * 4) / 4);
		fSystemUIScale = gUIScale;
	}

	fPlainSize = unscaled_size(fPlainFont.Size());
	fBoldSize = unscaled_size(fBoldFont.Size());
	fFixedSize = unscaled_size(fFixedFont.Size());
	fMenuFontSize = unscaled_size(fMenuInfo.font_size);
	if (uiScale > 0.0f)
		SetUIScale(uiScale, false);
	else if (fFontSettingsLoadStatus == B_OK) {
		// Save the migrated settings at once: if only "appearance" were saved
		// later, its menu size would be at 100% while "fonts" still has no
		// scale, and the next start would divide it again.
		Save(kFontSettings | kAppearanceSettings);
	}

	return B_OK;
}


status_t
DesktopSettingsPrivate::Save(uint32 mask)
{
#if TEST_MODE
	return B_OK;
#endif

	BPath basePath;
	status_t status = _GetPath(basePath);
	if (status != B_OK)
		return status;

	if (mask & kWorkspacesSettings) {
		BPath path(basePath);
		if (path.Append("workspaces") == B_OK) {
			BMessage settings('asws');
			settings.AddInt32("columns", fWorkspacesColumns);
			settings.AddInt32("rows", fWorkspacesRows);

			for (int32 i = 0; i < kMaxWorkspaces; i++) {
				settings.AddMessage("workspace", &fWorkspaceMessages[i]);
			}

			BFile file;
			status = file.SetTo(path.Path(), B_CREATE_FILE | B_ERASE_FILE
				| B_READ_WRITE);
			if (status == B_OK) {
				status = settings.Flatten(&file, NULL);
			}
		}
	}

	if (mask & kFontSettings) {
		BPath path(basePath);
		if (path.Append("fonts") == B_OK) {
			BMessage settings('asfn');

			settings.AddString("plain family", fPlainFont.Family());
			settings.AddString("plain style", fPlainFont.Style());
			settings.AddFloat("plain size", fPlainSize);

			settings.AddString("bold family", fBoldFont.Family());
			settings.AddString("bold style", fBoldFont.Style());
			settings.AddFloat("bold size", fBoldSize);

			settings.AddString("fixed family", fFixedFont.Family());
			settings.AddString("fixed style", fFixedFont.Style());
			settings.AddFloat("fixed size", fFixedSize);

			settings.AddInt32("hinting", gDefaultHintingMode);
			settings.AddFloat("ui scale", fSystemUIScale);

			BFile file;
			status = file.SetTo(path.Path(), B_CREATE_FILE | B_ERASE_FILE
				| B_READ_WRITE);
			if (status == B_OK) {
				status = settings.Flatten(&file, NULL);
			}
		}
	}

	if (mask & kMouseSettings) {
		BPath path(basePath);
		if (path.Append("mouse") == B_OK) {
			BMessage settings('asms');
			settings.AddInt32("mode", (int32)fMouseMode);
			settings.AddInt32("focus follows mouse mode",
				(int32)fFocusFollowsMouseMode);
			settings.AddBool("accept first click", fAcceptFirstClick);

			BFile file;
			status = file.SetTo(path.Path(), B_CREATE_FILE | B_ERASE_FILE
				| B_READ_WRITE);
			if (status == B_OK) {
				status = settings.Flatten(&file, NULL);
			}
		}
	}

	if (mask & kDraggerSettings) {
		BPath path(basePath);
		if (path.Append("dragger") == B_OK) {
			BMessage settings('asdg');
			settings.AddBool("show", fShowAllDraggers);

			BFile file;
			status = file.SetTo(path.Path(), B_CREATE_FILE | B_ERASE_FILE
				| B_READ_WRITE);
			if (status == B_OK) {
				status = settings.Flatten(&file, NULL);
			}
		}
	}

	if (mask & kAppearanceSettings) {
		BPath path(basePath);
		if (path.Append("appearance") == B_OK) {
			BMessage settings('aslk');
			settings.AddFloat("font size", fMenuFontSize);
			settings.AddString("font family", fMenuInfo.f_family);
			settings.AddString("font style", fMenuInfo.f_style);
			settings.AddInt32("bg color",
				(const int32&)fMenuInfo.background_color);
			settings.AddInt32("separator", fMenuInfo.separator);
			settings.AddBool("click to open", fMenuInfo.click_to_open);
			settings.AddBool("triggers always shown",
				fMenuInfo.triggers_always_shown);
			settings.AddBool("zsnake", fMenuInfo.zsnake);

			settings.AddBool("proportional", fScrollBarInfo.proportional);
			settings.AddBool("double arrows", fScrollBarInfo.double_arrows);
			settings.AddInt32("knob", fScrollBarInfo.knob);
			settings.AddInt32("min knob size", fScrollBarInfo.min_knob_size);

			settings.AddBool("subpixel antialiasing", gSubpixelAntialiasing);
			settings.AddBool("composited desktop", fCompositedDesktop);
			settings.AddBool("composited shadows", fCompositedShadows);
			settings.AddBool("composited rounded corners",
				fCompositedRoundedCorners);
			settings.AddBool("composited drag transparency",
				fCompositedDragTransparency);
			settings.AddBool("composited wobbly windows",
				fCompositedWobblyWindows);
			settings.AddInt8("composited wobbliness", fCompositedWobbliness);
			settings.AddInt8("composited glass", fCompositedGlass);
			settings.AddInt8("composited glass opacity",
				fCompositedGlassOpacity);
			settings.AddBool("composited lamp effect", fCompositedLampEffect);
			settings.AddInt8("subpixel average weight", gSubpixelAverageWeight);
			settings.AddBool("subpixel ordering", gSubpixelOrderingRGB);

			settings.AddString("control look", fControlLook);

			for (int32 i = 0; i < kColorWhichCount; i++) {
				char colorName[12];
				snprintf(colorName, sizeof(colorName), "color%" B_PRId32,
					(int32)index_to_color_which(i));
				settings.AddInt32(colorName, (const int32&)fShared.colors[i]);
			}

			{
				BAutolock locker(fAppearanceLock);
				settings.AddInt32("appearance mode", (int32)fAppearanceMode);
				settings.AddColor("accent color", fAccentColor);
				settings.AddUInt8("auto dark start",
					fAppearanceSchedule.dark_start_hour);
				settings.AddUInt8("auto dark end",
					fAppearanceSchedule.dark_end_hour);
			}
			{
				BAutolock locker(fNightShiftLock);
				settings.AddBool("night shift enabled", fNightShiftEnabled);
				settings.AddUInt32("night shift kelvin", fNightShiftKelvin);
			}

			BFile file;
			status = file.SetTo(path.Path(), B_CREATE_FILE | B_ERASE_FILE
				| B_READ_WRITE);
			if (status == B_OK) {
				status = settings.Flatten(&file, NULL);
			}
		}
	}

	return status;
}


void
DesktopSettingsPrivate::SetDefaultPlainFont(const ServerFont &font)
{
	fPlainFont = font;
	fPlainSize = unscaled_size(font.Size());
	fPlainFont.SetSize(fPlainSize * gUIScale);
	Save(kFontSettings);
}


const ServerFont &
DesktopSettingsPrivate::DefaultPlainFont() const
{
	return fPlainFont;
}


void
DesktopSettingsPrivate::SetDefaultBoldFont(const ServerFont &font)
{
	fBoldFont = font;
	fBoldSize = unscaled_size(font.Size());
	fBoldFont.SetSize(fBoldSize * gUIScale);
	Save(kFontSettings);
}


const ServerFont &
DesktopSettingsPrivate::DefaultBoldFont() const
{
	return fBoldFont;
}


void
DesktopSettingsPrivate::SetDefaultFixedFont(const ServerFont &font)
{
	fFixedFont = font;
	fFixedSize = unscaled_size(font.Size());
	fFixedFont.SetSize(fFixedSize * gUIScale);
	Save(kFontSettings);
}


const ServerFont &
DesktopSettingsPrivate::DefaultFixedFont() const
{
	return fFixedFont;
}


/*!	Fonts are kept at their scaled size and saved at 100%, so everything that
	reads them gets the size to draw with. The scaled sizes are always made
	from the 100% ones, so that any number of changes returns them exactly.
*/
void
DesktopSettingsPrivate::SetUIScale(float scale, bool save)
{
	const bool changed = ApplyUIScale(scale);
	fSystemUIScale = gUIScale;
	if (save && changed)
		Save(kFontSettings | kAppearanceSettings);
}


//!	Sets the scale saved for the system, without applying it.
void
DesktopSettingsPrivate::SetSystemUIScale(float scale)
{
	scale = clamp_ui_scale(scale);
	if (scale == fSystemUIScale)
		return;

	fSystemUIScale = scale;
	Save(kFontSettings | kAppearanceSettings);
}


/*!	Makes \a scale the one in use, which may be a workspace's own, without
	saving it. Returns whether it changed.
*/
bool
DesktopSettingsPrivate::ApplyUIScale(float scale)
{
	scale = clamp_ui_scale(scale);
	const bool changed = scale != gUIScale;

	gUIScale = scale;
	fPlainFont.SetSize(fPlainSize * scale);
	fBoldFont.SetSize(fBoldSize * scale);
	fFixedFont.SetSize(fFixedSize * scale);
	fMenuInfo.font_size = fMenuFontSize * scale;
	return changed;
}


/*!	Sets the scale Desktop::Init() picks for the screen when there are no
	font settings, without saving it.

	Before the scale existed, Desktop::Init() enlarged the fonts there instead,
	and set the menu font to the enlarged plain size on every boot. A menu size
	saved in that time is the enlarged size, not a 100% one, so the menu starts
	from the 100% plain size, as it did then. Otherwise 18 pt saved at 150%
	would become 27 pt.
*/
void
DesktopSettingsPrivate::SetAutoUIScale(float scale)
{
	fMenuFontSize = fPlainSize;
	SetUIScale(scale, false);
}


void
DesktopSettingsPrivate::SetScrollBarInfo(const scroll_bar_info& info)
{
	fScrollBarInfo = info;
	Save(kAppearanceSettings);
}


const scroll_bar_info&
DesktopSettingsPrivate::ScrollBarInfo() const
{
	return fScrollBarInfo;
}


void
DesktopSettingsPrivate::SetMenuInfo(const menu_info& info)
{
	fMenuInfo = info;
	fMenuFontSize = unscaled_size(info.font_size);
	fMenuInfo.font_size = fMenuFontSize * gUIScale;
	// Also update the ui_color
	SetUIColor(B_MENU_BACKGROUND_COLOR, info.background_color);
		// SetUIColor already saves the settings
}


const menu_info&
DesktopSettingsPrivate::MenuInfo() const
{
	return fMenuInfo;
}


void
DesktopSettingsPrivate::SetMouseMode(const mode_mouse mode)
{
	fMouseMode = mode;
	Save(kMouseSettings);
}


void
DesktopSettingsPrivate::SetFocusFollowsMouseMode(mode_focus_follows_mouse mode)
{
	fFocusFollowsMouseMode = mode;
	Save(kMouseSettings);
}


mode_mouse
DesktopSettingsPrivate::MouseMode() const
{
	return fMouseMode;
}


mode_focus_follows_mouse
DesktopSettingsPrivate::FocusFollowsMouseMode() const
{
	return fFocusFollowsMouseMode;
}


void
DesktopSettingsPrivate::SetAcceptFirstClick(const bool acceptFirstClick)
{
	fAcceptFirstClick = acceptFirstClick;
	Save(kMouseSettings);
}


bool
DesktopSettingsPrivate::AcceptFirstClick() const
{
	return fAcceptFirstClick;
}


void
DesktopSettingsPrivate::SetShowAllDraggers(bool show)
{
	fShowAllDraggers = show;
	Save(kDraggerSettings);
}


bool
DesktopSettingsPrivate::ShowAllDraggers() const
{
	return fShowAllDraggers;
}


void
DesktopSettingsPrivate::SetWorkspacesLayout(int32 columns, int32 rows)
{
	_ValidateWorkspacesLayout(columns, rows);
	fWorkspacesColumns = columns;
	fWorkspacesRows = rows;

	Save(kWorkspacesSettings);
}


int32
DesktopSettingsPrivate::WorkspacesCount() const
{
	return fWorkspacesColumns * fWorkspacesRows;
}


int32
DesktopSettingsPrivate::WorkspacesColumns() const
{
	return fWorkspacesColumns;
}


int32
DesktopSettingsPrivate::WorkspacesRows() const
{
	return fWorkspacesRows;
}


void
DesktopSettingsPrivate::SetWorkspacesMessage(int32 index, BMessage& message)
{
	if (index < 0 || index >= kMaxWorkspaces)
		return;

	fWorkspaceMessages[index] = message;
}


const BMessage*
DesktopSettingsPrivate::WorkspacesMessage(int32 index) const
{
	if (index < 0 || index >= kMaxWorkspaces)
		return NULL;

	return &fWorkspaceMessages[index];
}


void
DesktopSettingsPrivate::SetUIColor(color_which which, const rgb_color color,
									bool* changed)
{
	int32 index = color_which_to_index(which);
	if (index < 0 || index >= kColorWhichCount)
		return;

	if (changed != NULL)
		*changed = fShared.colors[index] != color;

	fShared.colors[index] = color;
	// TODO: deprecate the background_color member of the menu_info struct,
	// otherwise we have to keep this duplication...
	if (which == B_MENU_BACKGROUND_COLOR)
		fMenuInfo.background_color = color;

	Save(kAppearanceSettings);
}


void
DesktopSettingsPrivate::SetUIColors(const BMessage& colors, bool* changed)
{
	int32 count = colors.CountNames(B_RGB_32_BIT_TYPE);
	if (count <= 0)
		return;

	int32 index = 0;
	int32 colorIndex = 0;
	char* name = NULL;
	type_code type;
	rgb_color color;
	color_which which = B_NO_COLOR;

	while (colors.GetInfo(B_RGB_32_BIT_TYPE, index, &name, &type) == B_OK) {
		which = which_ui_color(name);
		colorIndex = color_which_to_index(which);
		if (colorIndex < 0 || colorIndex >= kColorWhichCount
			|| colors.FindColor(name, &color) != B_OK) {
			if (changed != NULL)
				changed[index] = false;

			++index;
			continue;
		}

		if (changed != NULL)
			changed[index] = fShared.colors[colorIndex] != color;

		fShared.colors[colorIndex] = color;

		if (which == (int32)B_MENU_BACKGROUND_COLOR)
			fMenuInfo.background_color = color;

		++index;
	}

	Save(kAppearanceSettings);
}


rgb_color
DesktopSettingsPrivate::UIColor(color_which which) const
{
	static const rgb_color invalidColor = {0, 0, 0, 0};
	int32 index = color_which_to_index(which);
	if (index < 0 || index >= kColorWhichCount)
		return invalidColor;

	return fShared.colors[index];
}


void
DesktopSettingsPrivate::SetAppearanceSettings(uint32 mask,
	appearance_mode mode, rgb_color accent,
	const appearance_schedule& schedule, bool save)
{
	{
		BAutolock locker(fAppearanceLock);
		if ((mask & BPrivate::AppearanceTheme::kAppearanceMaskMode) != 0
			&& BPrivate::AppearanceTheme::IsValidMode(mode)) {
			fAppearanceMode = mode;
		}
		if ((mask & BPrivate::AppearanceTheme::kAppearanceMaskAccent) != 0) {
			accent.alpha = 255;
			fAccentColor = accent;
		}
		if ((mask & BPrivate::AppearanceTheme::kAppearanceMaskSchedule) != 0
			&& BPrivate::AppearanceTheme::IsValidSchedule(schedule)) {
			fAppearanceSchedule = schedule;
		}
	}
	if (save)
		Save(kAppearanceSettings);
}


void
DesktopSettingsPrivate::GetAppearanceSettings(appearance_mode* mode,
	rgb_color* accent, appearance_schedule* schedule) const
{
	BAutolock locker(fAppearanceLock);
	if (mode != NULL)
		*mode = fAppearanceMode;
	if (accent != NULL)
		*accent = fAccentColor;
	if (schedule != NULL)
		*schedule = fAppearanceSchedule;
}


void
DesktopSettingsPrivate::SetNightShift(bool enabled, uint32 kelvin)
{
	{
		BAutolock locker(fNightShiftLock);
		fNightShiftEnabled = enabled;
		if (color_night_shift_kelvin_valid(kelvin))
			fNightShiftKelvin = kelvin;
	}
	Save(kAppearanceSettings);
}


void
DesktopSettingsPrivate::GetNightShift(bool* enabled, uint32* kelvin) const
{
	BAutolock locker(fNightShiftLock);
	if (enabled != NULL)
		*enabled = fNightShiftEnabled;
	if (kelvin != NULL)
		*kelvin = fNightShiftKelvin;
}


void
DesktopSettingsPrivate::SetCompositedDesktop(bool composited)
{
	fCompositedDesktop = composited;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedDesktop() const
{
	return fCompositedDesktop;
}


void
DesktopSettingsPrivate::SetCompositedShadows(bool shadows)
{
	fCompositedShadows = shadows;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedShadows() const
{
	return fCompositedShadows;
}


void
DesktopSettingsPrivate::SetCompositedRoundedCorners(bool rounded)
{
	fCompositedRoundedCorners = rounded;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedRoundedCorners() const
{
	return fCompositedRoundedCorners;
}


void
DesktopSettingsPrivate::SetCompositedDragTransparency(bool transparent)
{
	fCompositedDragTransparency = transparent;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedDragTransparency() const
{
	return fCompositedDragTransparency;
}


void
DesktopSettingsPrivate::SetCompositedWobblyWindows(bool wobbly)
{
	fCompositedWobblyWindows = wobbly;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedWobblyWindows() const
{
	return fCompositedWobblyWindows;
}


void
DesktopSettingsPrivate::SetCompositedWobbliness(uint8 wobbliness)
{
	fCompositedWobbliness = wobbliness;
	Save(kAppearanceSettings);
}


uint8
DesktopSettingsPrivate::CompositedWobbliness() const
{
	return fCompositedWobbliness;
}


void
DesktopSettingsPrivate::SetCompositedGlass(uint8 glass)
{
	fCompositedGlass = glass;
	Save(kAppearanceSettings);
}


uint8
DesktopSettingsPrivate::CompositedGlass() const
{
	return fCompositedGlass;
}


void
DesktopSettingsPrivate::SetCompositedGlassOpacity(uint8 opacity)
{
	fCompositedGlassOpacity = opacity;
	Save(kAppearanceSettings);
}


uint8
DesktopSettingsPrivate::CompositedGlassOpacity() const
{
	return fCompositedGlassOpacity;
}


void
DesktopSettingsPrivate::SetCompositedLampEffect(bool lamp)
{
	fCompositedLampEffect = lamp;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::CompositedLampEffect() const
{
	return fCompositedLampEffect;
}


void
DesktopSettingsPrivate::SetSubpixelAntialiasing(bool subpix)
{
	gSubpixelAntialiasing = subpix;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::SubpixelAntialiasing() const
{
	return gSubpixelAntialiasing;
}


void
DesktopSettingsPrivate::SetHinting(uint8 hinting)
{
	gDefaultHintingMode = hinting;
	Save(kFontSettings);
}


uint8
DesktopSettingsPrivate::Hinting() const
{
	return gDefaultHintingMode;
}


void
DesktopSettingsPrivate::SetSubpixelAverageWeight(uint8 averageWeight)
{
	gSubpixelAverageWeight = averageWeight;
	Save(kAppearanceSettings);
}


uint8
DesktopSettingsPrivate::SubpixelAverageWeight() const
{
	return gSubpixelAverageWeight;
}


void
DesktopSettingsPrivate::SetSubpixelOrderingRegular(bool subpixelOrdering)
{
	gSubpixelOrderingRGB = subpixelOrdering;
	Save(kAppearanceSettings);
}


bool
DesktopSettingsPrivate::IsSubpixelOrderingRegular() const
{
	return gSubpixelOrderingRGB;
}


status_t
DesktopSettingsPrivate::SetControlLook(const char* path)
{
	fControlLook = path;
	return Save(kAppearanceSettings);
}


const BString&
DesktopSettingsPrivate::ControlLook() const
{
	return fControlLook;
}


void
DesktopSettingsPrivate::_ValidateWorkspacesLayout(int32& columns,
	int32& rows) const
{
	if (columns < 1)
		columns = 1;
	if (rows < 1)
		rows = 1;

	if (columns > kMaxWorkspaces || rows > kMaxWorkspaces
		|| columns * rows > kMaxWorkspaces) {
		// Revert to defaults in case of invalid settings
		columns = 2;
		rows = 2;
	}
}


//	#pragma mark - read access


DesktopSettings::DesktopSettings(Desktop* desktop)
	:
	fSettings(desktop->fSettings.Get())
{

}


void
DesktopSettings::GetDefaultPlainFont(ServerFont &font) const
{
	font = fSettings->DefaultPlainFont();
}


void
DesktopSettings::GetDefaultBoldFont(ServerFont &font) const
{
	font = fSettings->DefaultBoldFont();
}


void
DesktopSettings::GetDefaultFixedFont(ServerFont &font) const
{
	font = fSettings->DefaultFixedFont();
}


void
DesktopSettings::GetScrollBarInfo(scroll_bar_info& info) const
{
	info = fSettings->ScrollBarInfo();
}


void
DesktopSettings::GetMenuInfo(menu_info& info) const
{
	info = fSettings->MenuInfo();
}


mode_mouse
DesktopSettings::MouseMode() const
{
	return fSettings->MouseMode();
}


mode_focus_follows_mouse
DesktopSettings::FocusFollowsMouseMode() const
{
	return fSettings->FocusFollowsMouseMode();
}


bool
DesktopSettings::AcceptFirstClick() const
{
	return fSettings->AcceptFirstClick();
}


bool
DesktopSettings::ShowAllDraggers() const
{
	return fSettings->ShowAllDraggers();
}


int32
DesktopSettings::WorkspacesCount() const
{
	return fSettings->WorkspacesCount();
}


float
DesktopSettings::SystemUIScale() const
{
	return fSettings->SystemUIScale();
}


int32
DesktopSettings::WorkspacesColumns() const
{
	return fSettings->WorkspacesColumns();
}


int32
DesktopSettings::WorkspacesRows() const
{
	return fSettings->WorkspacesRows();
}


const BMessage*
DesktopSettings::WorkspacesMessage(int32 index) const
{
	return fSettings->WorkspacesMessage(index);
}


rgb_color
DesktopSettings::UIColor(color_which which) const
{
	return fSettings->UIColor(which);
}


void
DesktopSettings::GetAppearanceSettings(appearance_mode* mode,
	rgb_color* accent, appearance_schedule* schedule) const
{
	fSettings->GetAppearanceSettings(mode, accent, schedule);
}


void
DesktopSettings::GetNightShift(bool* enabled, uint32* kelvin) const
{
	fSettings->GetNightShift(enabled, kelvin);
}


bool
DesktopSettings::CompositedDesktop() const
{
	return fSettings->CompositedDesktop();
}


bool
DesktopSettings::CompositedShadows() const
{
	return fSettings->CompositedShadows();
}


bool
DesktopSettings::CompositedRoundedCorners() const
{
	return fSettings->CompositedRoundedCorners();
}


bool
DesktopSettings::CompositedDragTransparency() const
{
	return fSettings->CompositedDragTransparency();
}


bool
DesktopSettings::CompositedWobblyWindows() const
{
	return fSettings->CompositedWobblyWindows();
}


uint8
DesktopSettings::CompositedWobbliness() const
{
	return fSettings->CompositedWobbliness();
}


uint8
DesktopSettings::CompositedGlass() const
{
	return fSettings->CompositedGlass();
}


uint8
DesktopSettings::CompositedGlassOpacity() const
{
	return fSettings->CompositedGlassOpacity();
}


bool
DesktopSettings::CompositedLampEffect() const
{
	return fSettings->CompositedLampEffect();
}


bool
DesktopSettings::SubpixelAntialiasing() const
{
	return fSettings->SubpixelAntialiasing();
}


uint8
DesktopSettings::Hinting() const
{
	return fSettings->Hinting();
}


uint8
DesktopSettings::SubpixelAverageWeight() const
{
	return fSettings->SubpixelAverageWeight();
}


bool
DesktopSettings::IsSubpixelOrderingRegular() const
{
	// True corresponds to RGB, false means BGR
	return fSettings->IsSubpixelOrderingRegular();
}


const BString&
DesktopSettings::ControlLook() const
{
	return fSettings->ControlLook();
}

//	#pragma mark - write access


LockedDesktopSettings::LockedDesktopSettings(Desktop* desktop)
	:
	DesktopSettings(desktop),
	fDesktop(desktop),
	fFontsChanged(false)
{
#if DEBUG
	if (desktop->fWindowLock.IsReadLocked())
		debugger("desktop read locked when trying to change settings");
#endif

	fDesktop->LockAllWindows();
}


LockedDesktopSettings::~LockedDesktopSettings()
{
	fDesktop->UnlockAllWindows();

	// Not while holding the lock: a window whose port is full can only drain
	// it once it gets the lock itself.
	if (fFontsChanged)
		fDesktop->BroadcastToAllWindows(AS_SYSTEM_FONT_CHANGED);
}


void
LockedDesktopSettings::SetDefaultPlainFont(const ServerFont &font)
{
	fSettings->SetDefaultPlainFont(font);
}


void
LockedDesktopSettings::SetDefaultBoldFont(const ServerFont &font)
{
	fSettings->SetDefaultBoldFont(font);
	fFontsChanged = true;
}


void
LockedDesktopSettings::SetDefaultFixedFont(const ServerFont &font)
{
	fSettings->SetDefaultFixedFont(font);
}


void
LockedDesktopSettings::SetSystemUIScale(float scale)
{
	fSettings->SetSystemUIScale(scale);
}


//!	Returns whether the scale in use changed.
bool
LockedDesktopSettings::ApplyUIScale(float scale)
{
	if (!fSettings->ApplyUIScale(scale))
		return false;

	fFontsChanged = true;
	return true;
}


void
LockedDesktopSettings::SetScrollBarInfo(const scroll_bar_info& info)
{
	fSettings->SetScrollBarInfo(info);
}


void
LockedDesktopSettings::SetMenuInfo(const menu_info& info)
{
	fSettings->SetMenuInfo(info);
}


void
LockedDesktopSettings::SetMouseMode(const mode_mouse mode)
{
	fSettings->SetMouseMode(mode);
}


void
LockedDesktopSettings::SetFocusFollowsMouseMode(mode_focus_follows_mouse mode)
{
	fSettings->SetFocusFollowsMouseMode(mode);
}


void
LockedDesktopSettings::SetAcceptFirstClick(const bool acceptFirstClick)
{
	fSettings->SetAcceptFirstClick(acceptFirstClick);
}


void
LockedDesktopSettings::SetShowAllDraggers(bool show)
{
	fSettings->SetShowAllDraggers(show);
}


void
LockedDesktopSettings::SetUIColors(const BMessage& colors, bool* changed)
{
	fSettings->SetUIColors(colors, changed);
}


void
LockedDesktopSettings::SetAppearanceSettings(uint32 mask,
	appearance_mode mode, rgb_color accent,
	const appearance_schedule& schedule, bool save)
{
	fSettings->SetAppearanceSettings(mask, mode, accent, schedule, save);
}


void
LockedDesktopSettings::SetNightShift(bool enabled, uint32 kelvin)
{
	fSettings->SetNightShift(enabled, kelvin);
}


void
LockedDesktopSettings::SetCompositedDesktop(bool composited)
{
	fSettings->SetCompositedDesktop(composited);
}


void
LockedDesktopSettings::SetCompositedShadows(bool shadows)
{
	fSettings->SetCompositedShadows(shadows);
}


void
LockedDesktopSettings::SetCompositedRoundedCorners(bool rounded)
{
	fSettings->SetCompositedRoundedCorners(rounded);
}


void
LockedDesktopSettings::SetCompositedDragTransparency(bool transparent)
{
	fSettings->SetCompositedDragTransparency(transparent);
}


void
LockedDesktopSettings::SetCompositedWobblyWindows(bool wobbly)
{
	fSettings->SetCompositedWobblyWindows(wobbly);
}


void
LockedDesktopSettings::SetCompositedWobbliness(uint8 wobbliness)
{
	fSettings->SetCompositedWobbliness(wobbliness);
}


void
LockedDesktopSettings::SetCompositedGlass(uint8 glass)
{
	fSettings->SetCompositedGlass(glass);
}


void
LockedDesktopSettings::SetCompositedGlassOpacity(uint8 opacity)
{
	fSettings->SetCompositedGlassOpacity(opacity);
}


void
LockedDesktopSettings::SetCompositedLampEffect(bool lamp)
{
	fSettings->SetCompositedLampEffect(lamp);
}


void
LockedDesktopSettings::SetSubpixelAntialiasing(bool subpix)
{
	fSettings->SetSubpixelAntialiasing(subpix);
}


void
LockedDesktopSettings::SetHinting(uint8 hinting)
{
	fSettings->SetHinting(hinting);
}


void
LockedDesktopSettings::SetSubpixelAverageWeight(uint8 averageWeight)
{
	fSettings->SetSubpixelAverageWeight(averageWeight);
}

void
LockedDesktopSettings::SetSubpixelOrderingRegular(bool subpixelOrdering)
{
	fSettings->SetSubpixelOrderingRegular(subpixelOrdering);
}


status_t
LockedDesktopSettings::SetControlLook(const char* path)
{
	return fSettings->SetControlLook(path);
}

