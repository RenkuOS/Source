/*
 * Copyright 2001-2024 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Mark Hogben
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Axel Dörfler, axeld@pinc-software.de
 *		Philippe Saint-Pierre, stpere@gmail.com
 *		Stephan Aßmus <superstippi@gmx.de>
 *		John Scipione, jscipione@gmail.com
 */


#include "FontSelectionView.h"

#include <algorithm>

#include <Box.h>
#include <Catalog.h>
#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <LayoutItem.h>
#include <Locale.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <Spinner.h>
#include <String.h>
#include <TextView.h>

#include <FontPrivate.h>

#include "AppearanceWindow.h"

#include <math.h>
#include <stdio.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Font Selection view"


static const float kMinSize = 8.0;
static const float kMaxSize = 72.0;

static const char* kPreviewText = B_TRANSLATE_COMMENT(
	"The quick brown fox jumps over the lazy dog.",
	"Don't translate this literally ! Use a phrase showing all chars "
	"from A to Z.");


// private font API
extern void _set_system_font_(const char *which, font_family family,
	font_style style, float size);
extern status_t _get_system_default_font_(const char* which,
	font_family family, font_style style, float* _size);


// The scale Appearance last asked for, until the system announces it
static float sRequestedScale = 0.0f;


/*!	Returns the 100% size of a size the system has at its scale, kept to a
	hundredth of a point as the app_server does, so that default sizes compare
	equal at scales like 115%.
*/
static float
unscaled_size(float size)
{
	return roundf(size / ui_scale() * 100) / 100;
}


// #pragma mark -


FontSelectionView::FontSelectionView(const char* name,
	const char* label, const BFont* currentFont)
	:
	BView(name, B_WILL_DRAW),
	fMessageTarget(this),
	fSentCount(0)
{
	if (currentFont == NULL)
		_GetSystemFont(fCurrentFont);
	else
		fCurrentFont = *currentFont;

	// Show and keep sizes at 100%, the system has them multiplied by the scale
	fCurrentFont.SetSize(unscaled_size(fCurrentFont.Size()));
	fSavedFont = fCurrentFont;

	fFontsMenu = new BPopUpMenu("font menu");

	// font menu
	fFontsMenuField = new BMenuField("fonts", label, fFontsMenu);
	fFontsMenuField->SetAlignment(B_ALIGN_RIGHT);

	// font size
	BMessage* fontSizeMessage = new BMessage(kMsgSetSize);
	fontSizeMessage->AddString("name", Name());

	fFontSizeSpinner = new BSpinner("font size", B_TRANSLATE("Size:"), fontSizeMessage);

	fFontSizeSpinner->SetRange(kMinSize, kMaxSize);
	fFontSizeSpinner->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	// preview
	// A string view would be enough if only it handled word-wrap.
	fPreviewTextView = new BTextView("preview text");
	fPreviewTextView->SetText(kPreviewText);
	fPreviewTextView->MakeResizable(false);
	fPreviewTextView->SetWordWrap(true);
	fPreviewTextView->MakeEditable(false);
	fPreviewTextView->MakeSelectable(false);
	fPreviewTextView->SetInsets(0, 0, 0, 0);
	fPreviewTextView->SetViewUIColor(ViewUIColor());
	fPreviewTextView->SetLowUIColor(LowUIColor());
	fPreviewTextView->SetHighUIColor(HighUIColor());

	_UpdatePreview();

	// box around preview
	fPreviewBox = new BBox("preview box", B_WILL_DRAW | B_FRAME_EVENTS);
	fPreviewBox->AddChild(BLayoutBuilder::Group<>(B_HORIZONTAL, 0)
		.Add(fPreviewTextView)
		.AddGlue()
		.SetInsets(B_USE_SMALL_SPACING)
		.View());

	// at 100%, so that a new view matches one that lived through a scale
	// change
	const float spacing = 5 * ui_scale();
	BLayoutBuilder::Grid<>(this, spacing, spacing)
		// add fonts menu and font size spinner
		.Add(fFontsMenuField->CreateLabelLayoutItem(), 0, 0)
		.Add(fFontsMenuField->CreateMenuBarLayoutItem(), 1, 0)
		.Add(BSpaceLayoutItem::CreateGlue(), 2, 0)
		.Add(fFontSizeSpinner, 4, 0)
		// add font preview
		.Add(BSpaceLayoutItem::CreateGlue(), 0, 1)
		.Add(fPreviewBox, 1, 1, 4)
		// spare width goes to the glue, so the spinner keeps its size
		// however often the scale changes
		.SetColumnWeight(4, 0)
		.SetInsets(0, B_USE_SMALL_SPACING, 0, B_USE_SMALL_SPACING);

	_SelectCurrentSize();
}


FontSelectionView::~FontSelectionView()
{
}


void
FontSelectionView::SetTarget(BHandler* messageTarget)
{
	fMessageTarget = messageTarget;
	fFontSizeSpinner->SetTarget(messageTarget);
}


void
FontSelectionView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case B_COLORS_UPDATED:
		{
			if (msg->HasColor(ui_color_name(B_PANEL_TEXT_COLOR))) {
				rgb_color textColor;
				if (msg->FindColor(ui_color_name(B_PANEL_TEXT_COLOR), &textColor) == B_OK) {
					BFont previewFont(fCurrentFont);
					previewFont.SetSize(fCurrentFont.Size() * ui_scale());
					fPreviewTextView->SetFontAndColor(&previewFont, B_FONT_ALL, &textColor);
				}
			}
			break;
		}

		case B_FONTS_UPDATED:
			// the font may have been changed elsewhere, and the scale
			_FollowSystemFont();
			_UpdatePreview();
			break;

		case kMsgSetSize:
		{
			int32 size = fFontSizeSpinner->Value();
			if (size == fCurrentFont.Size())
				break;

			fCurrentFont.SetSize(size);
			_UpdateFontPreview();
			break;
		}

		case kMsgSetFamily:
		{
			const char* family;
			if (msg->FindString("family", &family) != B_OK)
				break;

			font_style style;
			fCurrentFont.GetFamilyAndStyle(NULL, &style);

			BMenuItem* familyItem = fFontsMenu->FindItem(family);
			if (familyItem != NULL) {
				_SelectCurrentFont(false);

				BMenuItem* item = familyItem->Submenu()->FindItem(style);
				if (item == NULL)
					item = familyItem->Submenu()->ItemAt(0);

				if (item != NULL) {
					item->SetMarked(true);
					fCurrentFont.SetFamilyAndStyle(family, item->Label());
					_UpdateFontPreview();
				}
			}
			break;
		}

		case kMsgSetStyle:
		{
			const char* family;
			const char* style;
			if (msg->FindString("family", &family) != B_OK
				|| msg->FindString("style", &style) != B_OK)
				break;

			BMenuItem *familyItem = fFontsMenu->FindItem(family);
			if (!familyItem)
				break;

			_SelectCurrentFont(false);
			familyItem->SetMarked(true);

			fCurrentFont.SetFamilyAndStyle(family, style);
			_UpdateFontPreview();
			break;
		}

		default:
			BView::MessageReceived(msg);
	}
}


void
FontSelectionView::_SelectCurrentFont(bool select)
{
	font_family family;
	font_style style;
	fCurrentFont.GetFamilyAndStyle(&family, &style);

	BMenuItem *item = fFontsMenu->FindItem(family);
	if (item != NULL) {
		item->SetMarked(select);

		if (item->Submenu() != NULL) {
			item = item->Submenu()->FindItem(style);
			if (item != NULL)
				item->SetMarked(select);
		}
	}
}


void
FontSelectionView::_SelectCurrentSize()
{
	fFontSizeSpinner->SetValue((int32)roundf(fCurrentFont.Size()));
}


void
FontSelectionView::_UpdateFontPreview()
{
	_UpdateSystemFont();
	_UpdatePreview();
}


void
FontSelectionView::_UpdatePreview()
{
	BFont previewFont(fCurrentFont);
	previewFont.SetSize(fCurrentFont.Size() * ui_scale());
	fPreviewTextView->SetFontAndColor(&previewFont);

	// the width follows the scale, which may have just changed
	fPreviewTextWidth = be_control_look->DefaultLabelSpacing() * 58.0f;
	float lineCount = ceilf(previewFont.StringWidth(kPreviewText)
		/ fPreviewTextWidth);
	float height = fPreviewTextView->LineHeight(0) * lineCount;

	const float scale = ui_scale();
	if (scale != 1.0f) {
		// at least the size at 100% scaled, the pixels it covers that is,
		// with the line height as BTextView has it
		font_height fontHeight;
		fCurrentFont.GetHeight(&fontHeight);
		const float width = roundf(be_control_look->DefaultLabelSpacing()
			/ scale) * 58.0f;
		const float lineHeight = ceilf(fontHeight.ascent
			+ fontHeight.descent) + 1;
		fPreviewTextWidth = std::max(fPreviewTextWidth,
			roundf((width + 1) * scale) - 1);
		height = std::max(height,
			roundf((lineHeight * lineCount + 1) * scale) - 1);
	}

	fPreviewTextView->SetExplicitSize(BSize(fPreviewTextWidth, height));
}


/*!	Gets the system font this view chooses, at the size the system has.
*/
void
FontSelectionView::_GetSystemFont(BFont& font) const
{
	if (strcmp(Name(), "plain") == 0)
		font = *be_plain_font;
	else if (strcmp(Name(), "bold") == 0)
		font = *be_bold_font;
	else if (strcmp(Name(), "fixed") == 0)
		font = *be_fixed_font;
	else if (strcmp(Name(), "menu") == 0) {
		menu_info info;
		get_menu_info(&info);

		font.SetFamilyAndStyle(info.f_family, info.f_style);
		font.SetSize(info.font_size);
	}
}


/*!	Whether two fonts are the same at 100%, but for rounding at the scale.
*/
static bool
same_font(const BFont& a, const BFont& b)
{
	font_family familyA, familyB;
	font_style styleA, styleB;
	a.GetFamilyAndStyle(&familyA, &styleA);
	b.GetFamilyAndStyle(&familyB, &styleB);
	return strcmp(familyA, familyB) == 0 && strcmp(styleA, styleB) == 0
		&& fabsf(a.Size() - b.Size()) < 0.5f;
}


/*!	Shows the system font if it was changed elsewhere.
*/
void
FontSelectionView::_FollowSystemFont()
{
	BFont font;
	_GetSystemFont(font);
	font.SetSize(unscaled_size(font.Size()));

	if (same_font(font, fCurrentFont)) {
		// the system has caught up with this view
		fSentCount = 0;
		return;
	}

	// The fonts this view sent are announced as well, and maybe only after
	// it sent newer ones, which must stay.
	for (int32 i = 0; i < std::min(fSentCount, (int32)B_COUNT_OF(fSentFonts));
			i++) {
		if (same_font(font, fSentFonts[i]))
			return;
	}
	fSentCount = 0;

	font_family family;
	font_style style;
	font.GetFamilyAndStyle(&family, &style);

	_SelectCurrentFont(false);
	fCurrentFont.SetFamilyAndStyle(family, style);
	fCurrentFont.SetSize(font.Size());
	_SelectCurrentFont(true);
	_SelectCurrentSize();

	if (Window() != NULL)
		Window()->PostMessage(kMsgUpdate);
}


void
FontSelectionView::_UpdateSystemFont()
{
	fSentFonts[fSentCount++ % B_COUNT_OF(fSentFonts)] = fCurrentFont;

	font_family family;
	font_style style;
	fCurrentFont.GetFamilyAndStyle(&family, &style);

	if (strcmp(Name(), "menu") == 0) {
		// The menu font is not handled as a system font
		menu_info info;
		get_menu_info(&info);

		strlcpy(info.f_family, (const char*)family, B_FONT_FAMILY_LENGTH);
		strlcpy(info.f_style, (const char*)style, B_FONT_STYLE_LENGTH);
		info.font_size = fCurrentFont.Size() * RequestedScale();

		set_menu_info(&info);
	} else {
		_set_system_font_(Name(), family, style,
			fCurrentFont.Size() * RequestedScale());
	}
}


/*!	Notes the scale Appearance just asked for. set_ui_scale() doesn't wait,
	and ui_scale() changes only when B_FONTS_UPDATED arrives, but the
	app_server divides the font sizes it gets after the request by the new
	scale. Sizes sent until then are multiplied by this one.
*/
void
FontSelectionView::SetRequestedScale(float scale)
{
	sRequestedScale = scale;
}


/*!	The scale to send font sizes at: the one last asked for, until the
	system has announced it, and then the system's.
*/
float
FontSelectionView::RequestedScale()
{
	if (sRequestedScale == ui_scale())
		sRequestedScale = 0.0f;

	return sRequestedScale > 0.0f ? sRequestedScale : ui_scale();
}


void
FontSelectionView::SetDefaults()
{
	font_family family;
	font_style style;
	float size;
	const char* fontName;

	if (strcmp(Name(), "menu") == 0)
		fontName = "plain";
	else
		fontName = Name();

	if (_get_system_default_font_(fontName, family, style, &size) != B_OK) {
		Revert();
		return;
	}

	BFont defaultFont;
	defaultFont.SetFamilyAndStyle(family, style);
	defaultFont.SetSize(size);

	if (defaultFont == fCurrentFont)
		return;

	_SelectCurrentFont(false);

	fCurrentFont = defaultFont;
	_UpdateFontPreview();

	_SelectCurrentFont(true);
	_SelectCurrentSize();
}


void
FontSelectionView::Revert()
{
	if (!IsRevertable())
		return;

	_SelectCurrentFont(false);

	fCurrentFont = fSavedFont;
	_UpdateFontPreview();

	_SelectCurrentFont(true);
	_SelectCurrentSize();
}


bool
FontSelectionView::IsDefaultable()
{
	font_family defaultFamily;
	font_style defaultStyle;
	float defaultSize;
	const char* fontName;

	if (strcmp(Name(), "menu") == 0)
		fontName = "plain";
	else
		fontName = Name();

	if (_get_system_default_font_(fontName, defaultFamily, defaultStyle,
		&defaultSize) != B_OK) {
		return false;
	}

	font_family currentFamily;
	font_style currentStyle;
	float currentSize;

	fCurrentFont.GetFamilyAndStyle(&currentFamily, &currentStyle);
	currentSize = fCurrentFont.Size();

	return strcmp(currentFamily, defaultFamily) != 0
		|| strcmp(currentStyle, defaultStyle) != 0
		|| currentSize != defaultSize;
}


bool
FontSelectionView::IsRevertable()
{
	return fCurrentFont != fSavedFont;
}


void
FontSelectionView::UpdateFontsMenu()
{
	int32 numFamilies = count_font_families();

	fFontsMenu->RemoveItems(0, fFontsMenu->CountItems(), true);
	BFont font;
	fFontsMenu->GetFont(&font);

	font_family currentFamily;
	font_style currentStyle;
	fCurrentFont.GetFamilyAndStyle(&currentFamily, &currentStyle);

	for (int32 i = 0; i < numFamilies; i++) {
		font_family family;
		uint32 flags;
		if (get_font_family(i, &family, &flags) != B_OK)
			continue;

		// if we're setting the fixed font, we only want to show fixed and
		// full-and-half-fixed fonts
		if (strcmp(Name(), "fixed") == 0
			&& (flags
				& (B_IS_FIXED | B_PRIVATE_FONT_IS_FULL_AND_HALF_FIXED)) == 0) {
			continue;
		}

		BMenu* stylesMenu = new BMenu(family);
		stylesMenu->SetRadioMode(true);
		stylesMenu->SetFont(&font);

		BMessage* message = new BMessage(kMsgSetFamily);
		message->AddString("family", family);
		message->AddString("name", Name());

		BMenuItem* familyItem = new BMenuItem(stylesMenu, message);
		fFontsMenu->AddItem(familyItem);

		int32 numStyles = count_font_styles(family);

		for (int32 j = 0; j < numStyles; j++) {
			font_style style;
			if (get_font_style(family, j, &style, &flags) != B_OK)
				continue;

			message = new BMessage(kMsgSetStyle);
			message->AddString("family", (char*)family);
			message->AddString("style", (char*)style);
			message->AddString("name", Name());

			BMenuItem* item = new BMenuItem(style, message);

			if (!strcmp(style, currentStyle)
				&& !strcmp(family, currentFamily)) {
				item->SetMarked(true);
				familyItem->SetMarked(true);
			}
			stylesMenu->AddItem(item);
		}

		stylesMenu->SetTargetForItems(fMessageTarget);
	}

	fFontsMenu->SetTargetForItems(fMessageTarget);
}
