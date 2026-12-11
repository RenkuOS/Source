/*
 * Copyright 2001-2012, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Mark Hogben
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Axel Dörfler, axeld@pinc-software.de
 *		Philippe St-Pierre, stpere@gmail.com
 *		Stephan Aßmus <superstippi@gmx.de>
 */


#include "FontView.h"

#include <algorithm>

#include <math.h>
#include <string.h>

#include <Catalog.h>
#include <ControlLook.h>
#include <GridLayout.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <MessageRunner.h>
#include <Slider.h>
#include <SpaceLayoutItem.h>
#include <String.h>

#include "AppearanceWindow.h"
#include "FontSelectionView.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Font view"


static const uint32 kMsgCheckFonts = 'chkf';
static const uint32 kMsgSetScale = 'scal';
static const uint32 kMsgScaleModified = 'scmd';

// The slider counts in 5% steps: 20 = 100%, 60 = 300%
static const int32 kScaleStep = 5;
static const int32 kDefaultScale = 100;


FontView::FontView(const char* name)
	:
	BView(name, B_WILL_DRAW )
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fSavedScale = (int32)roundf(ui_scale() * 100 / kScaleStep) * kScaleStep;
	fScaleSlider = new BSlider("scale", NULL, new BMessage(kMsgSetScale),
		100 / kScaleStep, 300 / kScaleStep, B_HORIZONTAL);
	fScaleSlider->SetModificationMessage(new BMessage(kMsgScaleModified));
	fScaleSlider->SetHashMarks(B_HASH_MARKS_BOTTOM);
	fScaleSlider->SetHashMarkCount(5);
	fScaleSlider->SetLimitLabels("100%", "300%");
	fScaleSlider->SetValue(fSavedScale / kScaleStep);
	_UpdateScaleLabel();

	const char* plainLabel = B_TRANSLATE("Plain font:");
	const char* boldLabel = B_TRANSLATE("Bold font:");
	const char* fixedLabel = B_TRANSLATE("Fixed font:");
	const char* menuLabel = B_TRANSLATE("Menu font:");

	fPlainView = new FontSelectionView("plain", plainLabel);
	fBoldView = new FontSelectionView("bold", boldLabel);
	fFixedView = new FontSelectionView("fixed", fixedLabel);
	fMenuView = new FontSelectionView("menu", menuLabel);

	_UpdateLabelColumn();

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fScaleSlider)
		.AddStrut(be_control_look->DefaultItemSpacing())
		.Add(fPlainView)
		.Add(fBoldView)
		.Add(fFixedView)
		.Add(fMenuView)
		.Add(BSpaceLayoutItem::CreateVerticalStrut(5 * ui_scale()))
		.SetInsets(B_USE_WINDOW_SPACING);
}


void
FontView::AttachedToWindow()
{
	fScaleSlider->SetTarget(this);
	fPlainView->SetTarget(this);
	fBoldView->SetTarget(this);
	fFixedView->SetTarget(this);
	fMenuView->SetTarget(this);

	UpdateFonts();
	fRunner = new BMessageRunner(this, new BMessage(kMsgCheckFonts), 3000000);
		// every 3 seconds
}


void
FontView::DetachedFromWindow()
{
	delete fRunner;
	fRunner = NULL;
}


void
FontView::SetDefaults()
{
	// Fonts first: their sizes are sent multiplied by the current scale
	fPlainView->SetDefaults();
	fBoldView->SetDefaults();
	fFixedView->SetDefaults();
	fMenuView->SetDefaults();

	fScaleSlider->SetValue(kDefaultScale / kScaleStep);
	_UpdateScaleLabel();
	_SetScale(kDefaultScale);
}


void
FontView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgSetSize:
		case kMsgSetFamily:
		case kMsgSetStyle:
		{
			const char* name;
			if (message->FindString("name", &name) != B_OK)
				break;

			if (!strcmp(name, "plain"))
				fPlainView->MessageReceived(message);
			else if (!strcmp(name, "bold"))
				fBoldView->MessageReceived(message);
			else if (!strcmp(name, "fixed"))
				fFixedView->MessageReceived(message);
			else if (!strcmp(name, "menu"))
				fMenuView->MessageReceived(message);
			else
				break;

			Window()->PostMessage(kMsgUpdate);
			break;
		}

		case kMsgScaleModified:
			_UpdateScaleLabel();
			break;

		case kMsgSetScale:
			_UpdateScaleLabel();
			_SetScale(fScaleSlider->Value() * kScaleStep);
			Window()->PostMessage(kMsgUpdate);
			break;

		case B_FONTS_UPDATED:
			// The scale may have been changed elsewhere. Until the system
			// announces the one asked for here, the slider stays at it.
			fScaleSlider->SetValue((int32)roundf(
				FontSelectionView::RequestedScale() * 100 / kScaleStep));
			_UpdateScaleLabel();
			// the labels' width follows the scale
			_UpdateLabelColumn();
			break;

		case kMsgCheckFonts:
			if (update_font_families(true))
				UpdateFonts();
			break;

		default:
			BView::MessageReceived(message);
	}
}


void
FontView::Revert()
{
	// Fonts first: their sizes are sent multiplied by the current scale
	fPlainView->Revert();
	fBoldView->Revert();
	fFixedView->Revert();
	fMenuView->Revert();

	fScaleSlider->SetValue(fSavedScale / kScaleStep);
	_UpdateScaleLabel();
	_SetScale(fSavedScale);
}


void
FontView::UpdateFonts()
{
	fPlainView->UpdateFontsMenu();
	fBoldView->UpdateFontsMenu();
	fFixedView->UpdateFontsMenu();
	fMenuView->UpdateFontsMenu();
}


bool
FontView::IsDefaultable()
{
	return fScaleSlider->Value() * kScaleStep != kDefaultScale
		|| fPlainView->IsDefaultable()
		|| fBoldView->IsDefaultable()
		|| fFixedView->IsDefaultable()
		|| fMenuView->IsDefaultable();
}


bool
FontView::IsRevertable()
{
	return fScaleSlider->Value() * kScaleStep != fSavedScale
		|| fPlainView->IsRevertable()
		|| fBoldView->IsRevertable()
		|| fFixedView->IsRevertable()
		|| fMenuView->IsRevertable();
}


//!	Asks the system for a scale, in percent.
void
FontView::_SetScale(int32 percent)
{
	const float scale = percent / 100.0f;
	FontSelectionView::SetRequestedScale(scale);
	set_ui_scale(scale);
}


void
FontView::_UpdateScaleLabel()
{
	BString value;
	value << fScaleSlider->Value() * kScaleStep;
	BString label(B_TRANSLATE("Scale: %value%%"));
	label.ReplaceFirst("%value%", value);
	fScaleSlider->SetLabel(label);
}


//!	Sets the first column of each font's grid to the longest label's width.
void
FontView::_UpdateLabelColumn()
{
	BFont font;
	GetFont(&font);
		// the system font, which the labels use
	float longestLabel = font.StringWidth(B_TRANSLATE("Plain font:"));
	longestLabel = std::max(longestLabel,
		font.StringWidth(B_TRANSLATE("Bold font:")));
	longestLabel = std::max(longestLabel,
		font.StringWidth(B_TRANSLATE("Fixed font:")));
	longestLabel = std::max(longestLabel,
		font.StringWidth(B_TRANSLATE("Menu font:")));
	longestLabel += be_control_look->DefaultLabelSpacing();

	FontSelectionView* views[] = { fPlainView, fBoldView, fFixedView,
		fMenuView };
	for (size_t i = 0; i < B_COUNT_OF(views); i++) {
		((BGridLayout*)views[i]->GetLayout())->SetMinColumnWidth(0,
			longestLabel);
	}
}
