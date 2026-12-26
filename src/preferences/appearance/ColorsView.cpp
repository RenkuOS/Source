/*
 * Copyright 2002-2025 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		DarkWyrm, darkwyrm@earthlink.net
 *		Rene Gollent, rene@gollent.com
 *		John Scipione, jscipione@gmail.com
 *		Joseph Groover <looncraz@looncraz.net>
 */



#include <stdio.h>
#include <time.h>

#include <Alert.h>
#include <Alignment.h>
#include <Catalog.h>
#include <ColorItem.h>
#include <ColorListView.h>
#include <DefaultColors.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <GridView.h>
#include <HSL.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <MessageQueue.h>
#include <Messenger.h>
#include <Path.h>
#include <SeparatorView.h>

#include "AccentSwatchButton.h"
#include "AppearanceWindow.h"
#include "Colors.h"
#include "ColorsView.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Colors tab"


#define COLOR_DROPPED 'cldp'
#define AUTO_ADJUST_CHANGED 'madj'
#define UPDATE_COLOR 'upcl'
#define ATTRIBUTE_CHOSEN 'atch'
#define THEME_MODE_CHANGED 'thmd'
#define ACCENT_COLOR_CHANGED 'acnt'
#define AUTO_START_CHANGED 'asts'
#define AUTO_END_CHANGED 'aste'

using BPrivate::BColorItem;
using BPrivate::BColorListView;
using BPrivate::BColorPreview;


static BStringView*
make_aligned_label(const char* name, const char* text, alignment align)
{
	BStringView* label = new BStringView(name, text);
	label->SetExplicitAlignment(BAlignment(align, B_ALIGN_VERTICAL_CENTER));
	return label;
}


ColorsView::ColorsView(const char* name)
	:
	BView(name, B_WILL_DRAW),
	fLightRadio(NULL),
	fDarkRadio(NULL),
	fAutoRadio(NULL),
	fDarkStartField(NULL),
	fDarkEndField(NULL),
	fScheduleLabelItem(NULL),
	fScheduleControlsItem(NULL),
	fSavedMode(B_APPEARANCE_LIGHT),
	fCurrentMode(B_APPEARANCE_LIGHT),
	fSavedAccent(BPrivate::AppearanceTheme::DefaultAccent()),
	fCurrentAccent(BPrivate::AppearanceTheme::DefaultAccent()),
	fSavedSchedule(BPrivate::AppearanceTheme::DefaultSchedule()),
	fCurrentSchedule(BPrivate::AppearanceTheme::DefaultSchedule()),
	fWhich(B_PANEL_BACKGROUND_COLOR),
	fOpenedEffectiveDark(false),
	fOpenedStandardPalette(true)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	LoadSettings();
	_BuildThemeBar();

	fAutoSelectCheckBox = new BCheckBox(B_TRANSLATE("Automatically pick secondary colors"),
		new BMessage(AUTO_ADJUST_CHANGED));
	fAutoSelectCheckBox->SetValue(true);

	// Set up list of color attributes
	fAttrList = new BColorListView("AttributeList");

	fScrollView = new BScrollView("ScrollView", fAttrList, 0, false, true);
	fScrollView->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	fScrollView->SetExplicitMinSize(
		BSize(B_SIZE_UNSET, ceilf(be_plain_font->Size() * 7.5f)));

	_CreateItems();

	fColorPreview = new BColorPreview("color preview", "", new BMessage(COLOR_DROPPED));

	fPicker = new BColorControl(B_ORIGIN, B_CELLS_32x8, 8.0,
		"picker", new BMessage(UPDATE_COLOR));

	BGridView* themeBar = new BGridView(B_USE_DEFAULT_SPACING,
		B_USE_SMALL_SPACING);
	themeBar->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Grid<>(themeBar)
		.Add(make_aligned_label("themeLabel", B_TRANSLATE("Theme:"),
			B_ALIGN_RIGHT), 0, 0)
		.AddGroup(B_HORIZONTAL, B_USE_DEFAULT_SPACING, 1, 0)
			.Add(fLightRadio).Add(fDarkRadio).Add(fAutoRadio).AddGlue().End()
		.Add(make_aligned_label("accentLabel", B_TRANSLATE("Accent:"),
			B_ALIGN_RIGHT), 0, 1)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING, 1, 1)
			.Add(fAccentSwatches[0]).Add(fAccentSwatches[1])
			.Add(fAccentSwatches[2]).Add(fAccentSwatches[3])
			.Add(fAccentSwatches[4]).AddGlue().End()
		.Add(make_aligned_label("scheduleLabel", B_TRANSLATE("Dark hours:"),
			B_ALIGN_RIGHT), 0, 2)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING, 1, 2)
			.Add(fDarkStartField)
			.Add(make_aligned_label("scheduleToLabel", B_TRANSLATE("to"),
				B_ALIGN_CENTER))
			.Add(fDarkEndField).AddGlue().End();
	BGridLayout* themeGrid = themeBar->GridLayout();
	fScheduleLabelItem = themeGrid->ItemAt(0, 2);
	fScheduleControlsItem = themeGrid->ItemAt(1, 2);

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.Add(themeBar)
		.Add(new BSeparatorView(B_HORIZONTAL))
		.Add(fAutoSelectCheckBox)
		.Add(fScrollView, 10.0)
		.AddGroup(B_HORIZONTAL, B_USE_DEFAULT_SPACING)
			.Add(fColorPreview)
			.AddGlue()
			.Add(fPicker)
			.End()
		.SetInsets(B_USE_WINDOW_SPACING);

	_SyncThemeControls();

	fColorPreview->Parent()->SetExplicitMaxSize(BSize(B_SIZE_UNSET, fPicker->Bounds().Height()));
	fAttrList->SetSelectionMessage(new BMessage(ATTRIBUTE_CHOSEN));
}


ColorsView::~ColorsView()
{
}


void
ColorsView::AttachedToWindow()
{
	fLightRadio->SetTarget(this);
	fDarkRadio->SetTarget(this);
	fAutoRadio->SetTarget(this);
	for (int32 i = 0; i < BPrivate::AppearanceTheme::kAccentPresetCount; ++i)
		fAccentSwatches[i]->SetTarget(this);
	fDarkStartField->Menu()->SetTargetForItems(this);
	fDarkEndField->Menu()->SetTargetForItems(this);

	fAutoSelectCheckBox->SetTarget(this);
	fPicker->SetTarget(this);
	fAttrList->SetTarget(this);
	fColorPreview->SetTarget(this);

	fAttrList->Select(0);
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
}


void
ColorsView::MessageReceived(BMessage* message)
{
	if (message->WasDropped()) {
		char* name;
		type_code type;
		rgb_color* color;
		ssize_t size;
		if (message->GetInfo(B_RGB_COLOR_TYPE, 0, &name, &type) == B_OK
			&& message->FindData(name, type, (const void**)&color, &size) == B_OK) {
			BPoint dropLoc = message->DropPoint();
			if (fAttrList->Bounds().Contains(fAttrList->ConvertFromScreen(dropLoc))) {
				// dropped on color list view
				int32 index = fAttrList->IndexOf(fAttrList->ConvertFromScreen(dropLoc));
				bool selected = index == fAttrList->CurrentSelection();
				if (index < 0 || index >= fAttrList->CountItems() || selected)
					_SetCurrentColor(*color);
				else
					_SetColor(index, *color);

				Window()->PostMessage(kMsgUpdate);
			} else if (fColorPreview->Bounds().Contains(fColorPreview->ConvertFromScreen(dropLoc))
				|| fPicker->Bounds().Contains(fPicker->ConvertFromScreen(dropLoc))) {
				// dropped on color preview or color control
				_SetCurrentColor(*color);
				Window()->PostMessage(kMsgUpdate);
			}
		}
	}

	switch (message->what) {
		case UPDATE_COLOR:
		{
			// Received from the color fPicker when its color changes
			rgb_color color;
			int32 value = 0;
			if (message->FindInt32("be:value", &value) == B_OK) {
				uint32 raw = (uint32)value;
				color.red = (uint8)((raw >> 24) & 0xff);
				color.green = (uint8)((raw >> 16) & 0xff);
				color.blue = (uint8)((raw >> 8) & 0xff);
				color.alpha = 255;
			} else
				color = fPicker->ValueAsColor();

			_SetCurrentColor(color);
			Window()->PostMessage(kMsgUpdate);
			break;
		}

		case ATTRIBUTE_CHOSEN:
		{
			// Received when the user chooses a GUI fAttribute from the list

			int32 index = fAttrList->CurrentSelection();
			if (index < 0 || index >= fAttrList->CountItems())
				break;

			BColorItem* item = dynamic_cast<BColorItem*>(fAttrList->ItemAt(index));
			if (item != NULL) {
				fWhich = item->ColorWhich();
				rgb_color color = ui_color(fWhich);
				_SetCurrentColor(color);
			}
			break;
		}

		case AUTO_ADJUST_CHANGED:
		{
			_CreateItems();
			break;
		}

		case THEME_MODE_CHANGED:
		{
			int32 rawMode = B_APPEARANCE_LIGHT;
			if (message->FindInt32("mode", &rawMode) == B_OK)
				_ApplyMode((appearance_mode)rawMode);
			break;
		}

		case ACCENT_COLOR_CHANGED:
		{
			int32 index = -1;
			if (message->FindInt32("accent_index", &index) == B_OK
				&& index >= 0
				&& index < BPrivate::AppearanceTheme::kAccentPresetCount) {
				_ApplyAccent(
					BPrivate::AppearanceTheme::kAccentPresets[index].color);
			}
			break;
		}

		case AUTO_START_CHANGED:
		case AUTO_END_CHANGED:
		{
			int32 hour = 0;
			if (message->FindInt32("hour", &hour) == B_OK
				&& hour >= 0 && hour < 24) {
				appearance_schedule next = fCurrentSchedule;
				if (message->what == AUTO_START_CHANGED)
					next.dark_start_hour = (uint8)hour;
				else
					next.dark_end_hour = (uint8)hour;
				_ApplySchedule(next);
			}
			break;
		}

		case B_COLORS_UPDATED:
		{
			using namespace BPrivate::AppearanceTheme;

			bool wasRevertable = IsRevertable();
			fCurrentMode = ui_appearance_mode();
			fCurrentAccent = ui_accent_color();
			appearance_schedule sched = fCurrentSchedule;
			if (get_ui_appearance_schedule(&sched) == B_OK)
				fCurrentSchedule = sched;
			_SyncThemeControls();
			_RefreshFromSystemColors();
			if (!wasRevertable && fOpenedStandardPalette
				&& fSavedMode == B_APPEARANCE_AUTO && fCurrentMode == fSavedMode
				&& ColorsMatchRGB(fCurrentAccent, fSavedAccent)
				&& SchedulesEqual(fCurrentSchedule, fSavedSchedule)) {
				bool nowDark = ResolveEffectiveDark(fCurrentMode,
					fCurrentSchedule, _CurrentLocalHour());
				if (nowDark != fOpenedEffectiveDark
					&& _ColorsMatchStandardPalette(fCurrentColors, nowDark,
						fCurrentAccent)) {
					fOpenedEffectiveDark = nowDark;
					fPrevColors = fCurrentColors;
				}
			}
			if (Window() != NULL)
				Window()->PostMessage(kMsgUpdate);
			BView::MessageReceived(message);
			break;
		}

		default:
			BView::MessageReceived(message);
			break;
	}
}


void
ColorsView::LoadSettings()
{
	fDefaultColors.MakeEmpty();
	fCurrentColors.MakeEmpty();
	get_default_colors(&fDefaultColors);
	get_current_colors(&fCurrentColors);
	fPrevColors = fCurrentColors;

	fSavedMode = ui_appearance_mode();
	fCurrentMode = fSavedMode;

	fSavedAccent = ui_accent_color();
	fCurrentAccent = fSavedAccent;

	fSavedSchedule = BPrivate::AppearanceTheme::DefaultSchedule();
	get_ui_appearance_schedule(&fSavedSchedule);
	fCurrentSchedule = fSavedSchedule;

	fOpenedEffectiveDark = BPrivate::AppearanceTheme::ResolveEffectiveDark(
		fSavedMode, fSavedSchedule, _CurrentLocalHour());
	fOpenedStandardPalette = _ColorsMatchStandardPalette(fPrevColors,
		fOpenedEffectiveDark, fSavedAccent);
}


void
ColorsView::SetDefaults()
{
	using namespace BPrivate::AppearanceTheme;

	_ApplyThemeSettings(B_APPEARANCE_LIGHT, DefaultAccent(),
		DefaultSchedule());
	if (!fDefaultColors.HasSameData(fCurrentColors))
		_SetUIColors(fDefaultColors);
	_SyncThemeControls();
	_UpdatePreviews(fDefaultColors);

	// Use a default color that stands out to show errors clearly
	rgb_color color = fDefaultColors.GetColor(ui_color_name(fWhich),
		make_color(255, 0, 255));

	fPicker->SetValue(color);
	fColorPreview->SetColor(color);
	fColorPreview->Invalidate();

	Window()->PostMessage(kMsgUpdate);
}


void
ColorsView::Revert()
{
	using namespace BPrivate::AppearanceTheme;

	_ApplyThemeSettings(fSavedMode, fSavedAccent, fSavedSchedule);

	const bool nowEffectiveDark = ResolveEffectiveDark(fSavedMode, fSavedSchedule,
		_CurrentLocalHour());
	if (fSavedMode == B_APPEARANCE_AUTO && fOpenedStandardPalette
		&& nowEffectiveDark != fOpenedEffectiveDark) {
		if (set_ui_appearance_mode(fCurrentMode) == B_OK) {
			_RefreshFromSystemColors();
			fOpenedEffectiveDark = nowEffectiveDark;
			fPrevColors = fCurrentColors;
		}
	} else {
		if (!fPrevColors.HasSameData(fCurrentColors))
			_SetUIColors(fPrevColors);
		_UpdatePreviews(fCurrentColors);

		rgb_color color = fCurrentColors.GetColor(ui_color_name(fWhich),
			make_color(255, 0, 255));
		fPicker->SetValue(color);
		fColorPreview->SetColor(color);
		fColorPreview->Invalidate();
	}
	_SyncThemeControls();

	Window()->PostMessage(kMsgUpdate);
}


bool
ColorsView::IsDefaultable()
{
	using namespace BPrivate::AppearanceTheme;

	return fCurrentMode != B_APPEARANCE_LIGHT
		|| !ColorsMatchRGB(fCurrentAccent, DefaultAccent())
		|| !SchedulesEqual(fCurrentSchedule, DefaultSchedule())
		|| !fDefaultColors.HasSameData(fCurrentColors);
}


bool
ColorsView::IsRevertable()
{
	using namespace BPrivate::AppearanceTheme;

	return fCurrentMode != fSavedMode
		|| !ColorsMatchRGB(fCurrentAccent, fSavedAccent)
		|| !SchedulesEqual(fCurrentSchedule, fSavedSchedule)
		|| !fPrevColors.HasSameData(fCurrentColors);
}


void
ColorsView::_BuildThemeBar()
{
	using namespace BPrivate::AppearanceTheme;

	BMessage* lightMsg = new BMessage(THEME_MODE_CHANGED);
	lightMsg->AddInt32("mode", B_APPEARANCE_LIGHT);
	fLightRadio = new BRadioButton("lightMode", B_TRANSLATE("Light"),
		lightMsg);

	BMessage* darkMsg = new BMessage(THEME_MODE_CHANGED);
	darkMsg->AddInt32("mode", B_APPEARANCE_DARK);
	fDarkRadio = new BRadioButton("darkMode", B_TRANSLATE("Dark"), darkMsg);

	BMessage* autoMsg = new BMessage(THEME_MODE_CHANGED);
	autoMsg->AddInt32("mode", B_APPEARANCE_AUTO);
	fAutoRadio = new BRadioButton("autoMode", B_TRANSLATE("Auto"), autoMsg);

	static const char* const kAccentNames[] = {
		B_TRANSLATE_MARK("Renku Blue"),
		B_TRANSLATE_MARK("Amber"),
		B_TRANSLATE_MARK("Forest"),
		B_TRANSLATE_MARK("Graphite"),
		B_TRANSLATE_MARK("Plum")
	};
	for (int32 i = 0; i < kAccentPresetCount; ++i) {
		BMessage* msg = new BMessage(ACCENT_COLOR_CHANGED);
		msg->AddInt32("accent_index", i);
		char swatchName[24];
		snprintf(swatchName, sizeof(swatchName), "accent_%" B_PRId32, i);
		const char* label = i < (int32)B_COUNT_OF(kAccentNames)
			? B_TRANSLATE_NOCOLLECT(kAccentNames[i])
			: kAccentPresets[i].name;
		fAccentSwatches[i] = new AccentSwatchButton(swatchName, label,
			kAccentPresets[i].color, msg);
	}

	BPopUpMenu* startMenu = _BuildHourMenu(AUTO_START_CHANGED,
		fCurrentSchedule.dark_start_hour);
	fDarkStartField = new BMenuField("darkStart", NULL, startMenu);

	BPopUpMenu* endMenu = _BuildHourMenu(AUTO_END_CHANGED,
		fCurrentSchedule.dark_end_hour);
	fDarkEndField = new BMenuField("darkEnd", NULL, endMenu);
}


BPopUpMenu*
ColorsView::_BuildHourMenu(uint32 what, uint8 selectedHour)
{
	BPopUpMenu* menu = new BPopUpMenu("hourMenu");
	for (int32 hour = 0; hour < 24; ++hour) {
		char label[8];
		BPrivate::AppearanceTheme::FormatScheduleHour((uint8)hour, label,
			sizeof(label));
		BMessage* msg = new BMessage(what);
		msg->AddInt32("hour", hour);
		BMenuItem* item = new BMenuItem(label, msg);
		if (hour == (int32)(selectedHour % 24))
			item->SetMarked(true);
		menu->AddItem(item);
	}
	return menu;
}


void
ColorsView::_SyncThemeControls()
{
	using namespace BPrivate::AppearanceTheme;

	fLightRadio->SetValue(fCurrentMode == B_APPEARANCE_LIGHT
		? B_CONTROL_ON : B_CONTROL_OFF);
	fDarkRadio->SetValue(fCurrentMode == B_APPEARANCE_DARK
		? B_CONTROL_ON : B_CONTROL_OFF);
	fAutoRadio->SetValue(fCurrentMode == B_APPEARANCE_AUTO
		? B_CONTROL_ON : B_CONTROL_OFF);

	const int32 activePreset = FindAccentPresetIndex(fCurrentAccent);
	for (int32 i = 0; i < kAccentPresetCount; ++i) {
		fAccentSwatches[i]->SetValue(i == activePreset
			? B_CONTROL_ON : B_CONTROL_OFF);
	}

	if (BMenuItem* startItem
		= fDarkStartField->Menu()->ItemAt(fCurrentSchedule.dark_start_hour % 24)) {
		startItem->SetMarked(true);
	}
	if (BMenuItem* endItem
		= fDarkEndField->Menu()->ItemAt(fCurrentSchedule.dark_end_hour % 24)) {
		endItem->SetMarked(true);
	}

	const bool showSchedule = (fCurrentMode == B_APPEARANCE_AUTO);
	if (fScheduleLabelItem != NULL)
		fScheduleLabelItem->SetVisible(showSchedule);
	if (fScheduleControlsItem != NULL)
		fScheduleControlsItem->SetVisible(showSchedule);
}


void
ColorsView::_RefreshFromSystemColors()
{
	fCurrentColors.MakeEmpty();
	get_current_colors(&fCurrentColors);
	_UpdatePreviews(fCurrentColors);

	uint32 buttons = 0;
	BPoint where;
	fPicker->GetMouse(&where, &buttons, false);

	bool hasPendingUpdate = false;
	if (Window() != NULL && Window()->MessageQueue() != NULL) {
		BMessageQueue* queue = Window()->MessageQueue();
		if (queue->Lock()) {
			hasPendingUpdate = queue->FindMessage(UPDATE_COLOR, 0) != NULL;
			queue->Unlock();
		}
	}

	if (buttons == 0 && !hasPendingUpdate) {
		rgb_color color = ui_color(fWhich);
		fPicker->SetValue(color);
		fColorPreview->SetColor(color);
		fColorPreview->Invalidate();
	}
}


uint8
ColorsView::_CurrentLocalHour() const
{
	time_t now = time(NULL);
	struct tm localTime;
	return localtime_r(&now, &localTime) != NULL
		? (uint8)(localTime.tm_hour % 24) : 12;
}


bool
ColorsView::_ColorsMatchStandardPalette(const BMessage& colors, bool dark,
	rgb_color accent) const
{
	using namespace BPrivate::AppearanceTheme;

	rgb_color expected[kColorWhichCount];
	BuildPalette(dark, accent, expected);
	for (int32 i = 0; i < kColorWhichCount; ++i) {
		color_which which = index_to_color_which(i);
		if (color_which_to_index(which) < 0)
			continue;
		const char* name = ui_color_name(which);
		if (name == NULL)
			continue;
		rgb_color actual;
		if (colors.FindColor(name, &actual) == B_OK && actual != expected[i])
			return false;
	}
	return true;
}


void
ColorsView::_ApplyThemeSettings(appearance_mode mode, rgb_color accent,
	const appearance_schedule& schedule)
{
	if (!BPrivate::AppearanceTheme::SchedulesEqual(fCurrentSchedule, schedule)
		&& set_ui_appearance_schedule(schedule) == B_OK) {
		fCurrentSchedule = schedule;
	}
	if (!BPrivate::AppearanceTheme::ColorsMatchRGB(fCurrentAccent, accent)
		&& set_ui_accent_color(accent) == B_OK) {
		fCurrentAccent = accent;
	}
	if (fCurrentMode != mode && set_ui_appearance_mode(mode) == B_OK) {
		fCurrentMode = mode;
	}
}


bool
ColorsView::_ConfirmPaletteReset()
{
	bool dark = BPrivate::AppearanceTheme::ResolveEffectiveDark(fCurrentMode,
		fCurrentSchedule, _CurrentLocalHour());
	if (_ColorsMatchStandardPalette(fCurrentColors, dark, fCurrentAccent))
		return true;

	BAlert* alert = new BAlert(B_TRANSLATE("Replace custom colors?"),
		B_TRANSLATE("Changing the theme mode, accent, or dark hours will replace your customized colors."),
		B_TRANSLATE("Cancel"), B_TRANSLATE("Replace"), NULL,
		B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetShortcut(0, B_ESCAPE);
	return alert->Go() == 1;
}


void
ColorsView::_FinishThemeChange()
{
	_SyncThemeControls();
	_RefreshFromSystemColors();
	Window()->PostMessage(kMsgUpdate);
}


void
ColorsView::_ApplyMode(appearance_mode mode)
{
	if (mode == fCurrentMode)
		return;
	if (!_ConfirmPaletteReset() || set_ui_appearance_mode(mode) != B_OK) {
		_SyncThemeControls();
		return;
	}
	fCurrentMode = mode;
	_FinishThemeChange();
}


void
ColorsView::_ApplyAccent(rgb_color accent)
{
	if (BPrivate::AppearanceTheme::ColorsMatchRGB(accent, fCurrentAccent))
		return;
	if (!_ConfirmPaletteReset() || set_ui_accent_color(accent) != B_OK) {
		_SyncThemeControls();
		return;
	}
	fCurrentAccent = accent;
	_FinishThemeChange();
}


void
ColorsView::_ApplySchedule(const appearance_schedule& schedule)
{
	using namespace BPrivate::AppearanceTheme;

	if (SchedulesEqual(schedule, fCurrentSchedule))
		return;
	const uint8 hour = _CurrentLocalHour();
	bool flipsDark = ResolveEffectiveDark(fCurrentMode, schedule, hour)
		!= ResolveEffectiveDark(fCurrentMode, fCurrentSchedule, hour);
	if ((flipsDark && !_ConfirmPaletteReset())
		|| set_ui_appearance_schedule(schedule) != B_OK) {
		_SyncThemeControls();
		return;
	}
	fCurrentSchedule = schedule;
	_FinishThemeChange();
}


void
ColorsView::_CreateItems()
{
	while (fAttrList->CountItems() > 0)
		delete fAttrList->RemoveItem((int32)0);

	const bool autoSelect = fAutoSelectCheckBox->Value();
	const int32 count = color_description_count();
	for (int32 i = 0; i < count; i++) {
		const ColorDescription& description = *get_color_description(i);
		const color_which which = description.which;
		if (autoSelect) {
			if (which != B_PANEL_BACKGROUND_COLOR
					&& which != B_STATUS_BAR_COLOR
					&& which != B_WINDOW_TAB_COLOR) {
				continue;
			}
		}

		const char* text = B_TRANSLATE_NOCOLLECT(description.text);
		fAttrList->AddItem(new BColorItem(text, which, ui_color(which)));
	}

	if (Window() != NULL)
		fAttrList->Select(0);
}


void
ColorsView::_UpdatePreviews(const BMessage& colors)
{
	rgb_color color;
	for (int32 i = color_description_count() - 1; i >= 0; i--) {
		BColorItem* item = static_cast<BColorItem*>(fAttrList->ItemAt(i));
		if (item == NULL)
			continue;

		color = colors.GetColor(ui_color_name(item->ColorWhich()),
			make_color(255, 0, 255));

		item->SetColor(color);
		fAttrList->InvalidateItem(i);
	}
}


void
ColorsView::_SetUIColors(const BMessage& colors)
{
	set_ui_colors(&colors);
	fCurrentColors = colors;
}


void
ColorsView::_SetCurrentColor(rgb_color color)
{
	_SetColor(fAttrList->CurrentSelection(), color);
	fPicker->SetValue(color);
	fColorPreview->SetColor(color);
}


void
ColorsView::_SetColor(int32 index, rgb_color color)
{
	BColorItem* item = dynamic_cast<BColorItem*>(fAttrList->ItemAt(index));
	if (item != NULL) {
		item->SetColor(color);
		fAttrList->InvalidateItem(index);
		_SetColor(item->ColorWhich(), color);
	}
}


void
ColorsView::_SetColor(color_which which, rgb_color color)
{
	fCurrentColors.SetColor(ui_color_name(which), color);

	if (!fAutoSelectCheckBox->Value()) {
		if (ui_color(which) != color)
			set_ui_color(which, color);
		return;
	}

	// Protect against accidentally overwriting colors.
	if (ui_color(which) == color)
		return;

	if (which == B_PANEL_BACKGROUND_COLOR) {
		const bool isDark = color.IsDark();

		fCurrentColors.SetColor(ui_color_name(B_MENU_BACKGROUND_COLOR), color);

		const rgb_color menuSelectedBackground
			= tint_color(color, isDark ? 0.8 /* lighten "< 1" */ : B_DARKEN_2_TINT);
		fCurrentColors.SetColor(ui_color_name(B_MENU_SELECTED_BACKGROUND_COLOR),
			menuSelectedBackground);

		const rgb_color controlBackground = tint_color(color,
			0.84 /* lighten "< 1" */);
		fCurrentColors.SetColor(ui_color_name(B_CONTROL_BACKGROUND_COLOR), controlBackground);
		fCurrentColors.SetColor(ui_color_name(B_SCROLL_BAR_THUMB_COLOR), controlBackground);

		const rgb_color controlBorder
			= tint_color(color, isDark ? 0.4875 : 1.20 /* lighten/darken "1.5" */);
		fCurrentColors.SetColor(ui_color_name(B_CONTROL_BORDER_COLOR), controlBorder);

		const rgb_color windowBorder = tint_color(color, 0.75);
		fCurrentColors.SetColor(ui_color_name(B_WINDOW_BORDER_COLOR), windowBorder);

		const rgb_color inactiveWindowBorder = tint_color(color, B_LIGHTEN_1_TINT);
		fCurrentColors.SetColor(ui_color_name(B_WINDOW_INACTIVE_TAB_COLOR),
			inactiveWindowBorder);
		fCurrentColors.SetColor(ui_color_name(B_WINDOW_INACTIVE_BORDER_COLOR),
			inactiveWindowBorder);

		const rgb_color listSelectedBackground
			= tint_color(color, isDark ? 0.77 : 1.12 /* lighten/darken "< 1" */ );
		fCurrentColors.SetColor(ui_color_name(B_LIST_SELECTED_BACKGROUND_COLOR),
			listSelectedBackground);

		const color_which fromDefaults[] = {
			B_MENU_ITEM_TEXT_COLOR,
			B_MENU_SELECTED_ITEM_TEXT_COLOR,
			B_MENU_SELECTED_BORDER_COLOR,
			B_PANEL_TEXT_COLOR,
			B_DOCUMENT_BACKGROUND_COLOR,
			B_DOCUMENT_TEXT_COLOR,
			B_CONTROL_TEXT_COLOR,
			B_NAVIGATION_PULSE_COLOR,
			B_WINDOW_INACTIVE_TEXT_COLOR,
			B_LIST_BACKGROUND_COLOR,
			B_LIST_ITEM_TEXT_COLOR,
			B_LIST_SELECTED_ITEM_TEXT_COLOR,

			B_SHINE_COLOR,
			B_SHADOW_COLOR,

			B_LINK_TEXT_COLOR,
			B_LINK_HOVER_COLOR,
			B_LINK_ACTIVE_COLOR,
			B_LINK_VISITED_COLOR,
		};
		for (size_t i = 0; i < B_COUNT_OF(fromDefaults); i++)
			fCurrentColors.SetColor(ui_color_name(fromDefaults[i])
				, BPrivate::GetSystemColor(fromDefaults[i], isDark));
	} else if (which == B_STATUS_BAR_COLOR) {
		const hsl_color statusColorHSL = hsl_color::from_rgb(color);

		hsl_color controlHighlight = statusColorHSL;
		controlHighlight.saturation = max_c(0.2f, controlHighlight.saturation / 2.f);
		fCurrentColors.SetColor(ui_color_name(B_CONTROL_HIGHLIGHT_COLOR)
			, controlHighlight.to_rgb());

		hsl_color controlMark = statusColorHSL;
		controlMark.saturation = max_c(0.2f, controlMark.saturation * 0.67f);
		controlMark.lightness = max_c(0.25f, controlMark.lightness * 0.55f);
		fCurrentColors.SetColor(ui_color_name(B_CONTROL_MARK_COLOR), controlMark.to_rgb());

		rgb_color keyboardNav; {
			hsl_color keyboardNavHSL = statusColorHSL;
			keyboardNavHSL.lightness = max_c(0.2f, keyboardNavHSL.lightness * 0.75f);
			keyboardNav = keyboardNavHSL.to_rgb();

			// Use primary color channel only.
			if (keyboardNav.blue >= max_c(keyboardNav.red, keyboardNav.green))
				keyboardNav.red = keyboardNav.green = 0;
			else if (keyboardNav.red >= max_c(keyboardNav.green, keyboardNav.blue))
				keyboardNav.green = keyboardNav.blue = 0;
			else
				keyboardNav.red = keyboardNav.blue = 0;
		}
		fCurrentColors.SetColor(ui_color_name(B_KEYBOARD_NAVIGATION_COLOR), keyboardNav);
	} else if (which == B_WINDOW_TAB_COLOR) {
		const bool isDark = color.IsDark();
		const hsl_color tabColorHSL = hsl_color::from_rgb(color);
		const float tabColorSaturation
			= tabColorHSL.saturation != 0 ? tabColorHSL.saturation : tabColorHSL.lightness;

		fCurrentColors.SetColor(ui_color_name(B_WINDOW_TEXT_COLOR),
			BPrivate::GetSystemColor(B_WINDOW_TEXT_COLOR, isDark));
		fCurrentColors.SetColor(ui_color_name(B_TOOL_TIP_TEXT_COLOR),
			BPrivate::GetSystemColor(B_TOOL_TIP_TEXT_COLOR, isDark));

		const rgb_color toolTipBackground = tint_color(color, isDark ? 1.7 : 0.15);
		fCurrentColors.SetColor(ui_color_name(B_TOOL_TIP_BACKGROUND_COLOR), toolTipBackground);

		hsl_color success = hsl_color::from_rgb(BPrivate::GetSystemColor(B_SUCCESS_COLOR, isDark));
		success.saturation = max_c(0.25f, tabColorSaturation * 0.68f);
		fCurrentColors.SetColor(ui_color_name(B_SUCCESS_COLOR), success.to_rgb());

		hsl_color failure = hsl_color::from_rgb(BPrivate::GetSystemColor(B_FAILURE_COLOR, isDark));
		failure.saturation = max_c(0.25f, tabColorSaturation);
		fCurrentColors.SetColor(ui_color_name(B_FAILURE_COLOR), failure.to_rgb());
	}
	set_ui_colors(&fCurrentColors);
}
