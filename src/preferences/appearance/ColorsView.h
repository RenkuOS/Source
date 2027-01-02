/*
 * Copyright 2002-2025, Haiku. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		DarkWyrm (darkwyrm@earthlink.net)
 *		Rene Gollent (rene@gollent.com)
 *		Stephan Aßmus <superstippi@gmx.de>
 *		Joseph Groover <looncraz@looncraz.net>
 */
#ifndef COLORS_VIEW_H_
#define COLORS_VIEW_H_


#include <AppearanceTheme.h>
#include <Button.h>
#include <CheckBox.h>
#include <ColorControl.h>
#include <ColorPreview.h>
#include <LayoutItem.h>
#include <ListItem.h>
#include <ListView.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Message.h>
#include <PopUpMenu.h>
#include <RadioButton.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <String.h>
#include <StringView.h>
#include <View.h>

#include <DecorInfo.h>

class AccentSwatchButton;


class ColorsView : public BView {
public:
								ColorsView(const char *name);
	virtual						~ColorsView();

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage *msg);

			void				LoadSettings();

			void				SetDefaults();
			void				Revert();

			bool				IsDefaultable();
			bool				IsRevertable();

private:
			void				_BuildThemeBar();
			BPopUpMenu*			_BuildHourMenu(uint32 what,
									uint8 selectedHour);
			void				_SyncThemeControls();
			void				_RefreshFromSystemColors();
			void				_ApplyMode(appearance_mode mode);
			void				_ApplyAccent(rgb_color accent);
			void				_ApplySchedule(
									const appearance_schedule& schedule);
			void				_FinishThemeChange();
			void				_ApplyThemeSettings(appearance_mode mode,
									rgb_color accent,
									const appearance_schedule& schedule);
			uint8				_CurrentLocalHour() const;
			bool				_ColorsMatchStandardPalette(
									const BMessage& colors, bool dark,
									rgb_color accent) const;
			bool				_ConfirmPaletteReset();

			void				_CreateItems();
			void				_UpdatePreviews(const BMessage& colors);

			void				_SetColor(int32 index, rgb_color color);
			void				_SetColor(color_which which, rgb_color color);
			void				_SetCurrentColor(rgb_color color);
			void				_SetUIColors(const BMessage& colors);

private:
			BRadioButton*		fLightRadio;
			BRadioButton*		fDarkRadio;
			BRadioButton*		fAutoRadio;
			AccentSwatchButton*	fAccentSwatches[
									BPrivate::AppearanceTheme::kAccentPresetCount];
			BMenuField*			fDarkStartField;
			BMenuField*			fDarkEndField;
			BLayoutItem*		fScheduleLabelItem;
			BLayoutItem*		fScheduleControlsItem;

			appearance_mode		fSavedMode;
			appearance_mode		fCurrentMode;
			rgb_color			fSavedAccent;
			rgb_color			fCurrentAccent;
			appearance_schedule	fSavedSchedule;
			appearance_schedule	fCurrentSchedule;

			BColorControl*		fPicker;

			BCheckBox*			fAutoSelectCheckBox;
			BListView*			fAttrList;

			color_which			fWhich;

			BScrollView*		fScrollView;

			BPrivate::BColorPreview*	fColorPreview;

			BMessage			fPrevColors;
			BMessage			fDefaultColors;
			BMessage			fCurrentColors;

			bool				fOpenedEffectiveDark;
			bool				fOpenedStandardPalette;
};


#endif	// COLORS_VIEW_H_
