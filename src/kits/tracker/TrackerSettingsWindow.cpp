/*
Open Tracker License

Terms and Conditions

Copyright (c) 1991-2000, Be Incorporated. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice applies to all licensees
and shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF TITLE, MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
BE INCORPORATED BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF, OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

Except as contained in this notice, the name of Be Incorporated shall not be
used in advertising or otherwise to promote the sale, use or other dealings in
this Software without prior written authorization from Be Incorporated.

Tracker(TM), Be(R), BeOS(R), and BeIA(TM) are trademarks or registered trademarks
of Be Incorporated in the United States and other countries. Other brand product
names are registered trademarks or trademarks of their respective holders.
All rights reserved.
*/


#include <math.h>

#include <Catalog.h>
#include <ControlLook.h>
#include <Font.h>
#include <GroupLayout.h>
#include <GroupView.h>
#include <InterfaceDefs.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <String.h>

#include "TrackerSettings.h"
#include "TrackerSettingsWindow.h"


namespace BPrivate {

class SettingsItem : public BStringItem {
public:
	SettingsItem(const char* label, SettingsView* view);

	void DrawItem(BView* owner, BRect rect, bool drawEverything);
	void Update(BView* owner, const BFont* font);

	SettingsView* View();

private:
	SettingsView* fSettingsView;
};


static rgb_color
renku_accent_color()
{
	return make_color(253, 91, 2);
}


static rgb_color
renku_card_color()
{
	return make_color(248, 248, 245);
}


static rgb_color
renku_sidebar_color()
{
	return tint_color(ui_color(B_PANEL_BACKGROUND_COLOR),
		B_LIGHTEN_1_TINT);
}


static void
adopt_card_color(BView* view)
{
	// controls draw their label and passive background with their view
	// color. a page dropped on the card still carries panel-colored
	// children, which show up as gray boxes on the light card, so any
	// view that still uses the default panel background adopts the
	// card color. document-colored parts (text inputs, lists) manage
	// their own colors and are left alone.
	rgb_color card = renku_card_color();
	if (view->ViewColor() == ui_color(B_PANEL_BACKGROUND_COLOR)) {
		view->SetViewColor(card);
		view->SetLowColor(card);
	}
	for (BView* child = view->ChildAt(0); child != NULL;
		child = child->NextSibling()) {
		adopt_card_color(child);
	}
}


class SettingsHeaderView : public BView {
public:
	SettingsHeaderView()
		:
		BView("SettingsHeaderView", B_WILL_DRAW)
	{
		SetViewColor(renku_card_color());
		SetLowColor(renku_card_color());
		SetExplicitMinSize(BSize(B_SIZE_UNSET, 72));
		SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, 72));
	}

	void SetPage(const char* title, const char* subtitle)
	{
		if (fTitle == title && fSubtitle == subtitle)
			return;

		fTitle = title;
		fSubtitle = subtitle;
		Invalidate();
	}

	virtual void Draw(BRect updateRect)
	{
		BRect bounds = Bounds();
		(void)updateRect;
		SetHighColor(renku_card_color());
		FillRect(bounds);

		BRect accent(18, 18, 22, 54);
		SetHighColor(renku_accent_color());
		FillRoundRect(accent, 2, 2);

		font_height fontHeight;
		BFont font;

		font = *be_plain_font;
		font.SetSize(10);
		SetFont(&font);
		SetHighColor(make_color(105, 105, 100));
		GetFontHeight(&fontHeight);
		DrawString("TRACKER", BPoint(34,
			14 + fontHeight.ascent));

		font = *be_bold_font;
		font.SetSize(16);
		SetFont(&font);
		SetHighColor(make_color(35, 35, 32));
		GetFontHeight(&fontHeight);
		DrawString(fTitle.String(), BPoint(34,
			34 + fontHeight.ascent));

		font = *be_plain_font;
		font.SetSize(10.5f);
		SetFont(&font);
		SetHighColor(make_color(105, 105, 100));
		GetFontHeight(&fontHeight);
		DrawString(fSubtitle.String(), BPoint(34,
			55 + fontHeight.ascent / 2));

		SetHighColor(tint_color(renku_accent_color(), B_LIGHTEN_1_TINT));
		FillRect(BRect(bounds.left, bounds.bottom - 1,
			bounds.right, bounds.bottom));
	}

private:
	BString fTitle;
	BString fSubtitle;
};


class SettingsSidebarView : public BView {
public:
	SettingsSidebarView()
		:
		BView("SettingsSidebarView", B_WILL_DRAW)
	{
		SetViewColor(renku_sidebar_color());
		SetLowColor(renku_sidebar_color());
		SetExplicitMinSize(BSize(168, B_SIZE_UNSET));
		SetExplicitMaxSize(BSize(168, B_SIZE_UNLIMITED));
	}

	virtual void Draw(BRect updateRect)
	{
		BRect bounds = Bounds();
		(void)updateRect;
		SetHighColor(renku_sidebar_color());
		FillRect(bounds);

		SetHighColor(tint_color(ui_color(B_PANEL_BACKGROUND_COLOR),
			B_DARKEN_2_TINT));
		StrokeLine(BPoint(bounds.right, bounds.top),
			BPoint(bounds.right, bounds.bottom));
	}
};


class SettingsCardView : public BGroupView {
public:
	SettingsCardView()
		:
		BGroupView("SettingsCardView", B_VERTICAL, 0)
	{
		SetFlags(Flags() | B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE);
		SetViewColor(renku_card_color());
		SetLowColor(renku_card_color());
		GroupLayout()->SetInsets(18, 16, 18, 16);
	}

	virtual void Draw(BRect updateRect)
	{
		BRect bounds = Bounds();
		(void)updateRect;
		SetHighColor(renku_card_color());
		FillRoundRect(bounds, 10, 10);

		SetHighColor(tint_color(ui_color(B_PANEL_BACKGROUND_COLOR),
			B_DARKEN_2_TINT));
		StrokeRoundRect(bounds, 10, 10);
	}
};

}	// namespace BPrivate


const uint32 kSettingsViewChanged = 'Svch';
const uint32 kDefaultsButtonPressed = 'Apbp';
const uint32 kRevertButtonPressed = 'Rebp';


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "TrackerSettingsWindow"


//	#pragma mark - TrackerSettingsWindow


TrackerSettingsWindow::TrackerSettingsWindow()
	:
	BWindow(BRect(80, 80, 760, 560), B_TRANSLATE("Tracker Settings"),
		B_TITLED_WINDOW, B_NOT_MINIMIZABLE | B_NOT_RESIZABLE
			| B_ASYNCHRONOUS_CONTROLS | B_NOT_ZOOMABLE
			| B_AUTO_UPDATE_SIZE_LIMITS)
{
	fHeaderView = new SettingsHeaderView();

	fSettingsTypeListView = new BListView("SettingsTypeListView",
		B_SINGLE_SELECTION_LIST);
	fSettingsTypeListView->SetViewColor(renku_sidebar_color());
	fSettingsTypeListView->SetLowColor(renku_sidebar_color());
	fSettingsTypeListView->SetExplicitMinSize(BSize(144, B_SIZE_UNSET));
	fSettingsTypeListView->SetExplicitMaxSize(
		BSize(144, B_SIZE_UNLIMITED));

	SettingsSidebarView* sidebar = new SettingsSidebarView();

	fDefaultsButton = new BButton("Defaults", B_TRANSLATE("Defaults"),
		new BMessage(kDefaultsButtonPressed));
	fDefaultsButton->SetEnabled(false);

	fRevertButton = new BButton("Revert", B_TRANSLATE("Revert"),
		new BMessage(kRevertButtonPressed));
	fRevertButton->SetEnabled(false);

	fSettingsContainer = new SettingsCardView();
	fSettingsContainer->SetExplicitMaxSize(
		BSize(B_SIZE_UNLIMITED, B_SIZE_UNLIMITED));
	fSettingsContainer->SetExplicitAlignment(
		BAlignment(B_ALIGN_USE_FULL_WIDTH, B_ALIGN_USE_FULL_HEIGHT));

//	const float spacing = be_control_look->DefaultItemSpacing();

	BLayoutBuilder::Group<>(sidebar, B_VERTICAL, 0)
		.Add(fSettingsTypeListView)
		.AddGlue()
		.SetInsets(8, 12, 8, 12);

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fHeaderView, 0)
		.AddGroup(B_HORIZONTAL, 0)
			.Add(sidebar, 0)
			.AddGroup(B_VERTICAL, 8)
				.Add(fSettingsContainer, 1)
				.AddGroup(B_HORIZONTAL, B_USE_DEFAULT_SPACING, 0)
					.AddGlue()
					.Add(fRevertButton)
					.Add(fDefaultsButton)
					.End()
				.SetInsets(12, 12, 12, 12)
				.End()
			.End()
		.End();

	fSettingsTypeListView->AddItem(new SettingsItem(B_TRANSLATE("Desktop"),
		new DesktopSettingsView()), kDesktopSettings);
	fSettingsTypeListView->AddItem(new SettingsItem(B_TRANSLATE("Windows"),
		new WindowsSettingsView()), kWindowsSettings);
	fSettingsTypeListView->AddItem(new SettingsItem(
		B_TRANSLATE("Volume icons"), new SpaceBarSettingsView()),
		kSpaceBarSettings);
	fSettingsTypeListView->AddItem(new SettingsItem(
		B_TRANSLATE("Disk mount"), new AutomountSettingsPanel()),
		kAutomountSettings);

	fSettingsTypeListView->SetSelectionMessage(
		new BMessage(kSettingsViewChanged));
	fSettingsTypeListView->Select(0);
}


bool
TrackerSettingsWindow::QuitRequested()
{
	if (IsHidden())
		return true;

	Hide();
	return false;
}


void
TrackerSettingsWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kSettingsContentsModified:
			_HandleChangedContents();
			break;

		case kDefaultsButtonPressed:
			_HandlePressedDefaultsButton();
			break;

		case kRevertButtonPressed:
			_HandlePressedRevertButton();
			break;

		case kSettingsViewChanged:
			_HandleChangedSettingsView();
			break;

		default:
			_inherited::MessageReceived(message);
			break;
	}
}


void
TrackerSettingsWindow::Show()
{
	if (Lock()) {
		int32 itemCount = fSettingsTypeListView->CountItems();

		for (int32 i = 0; i < itemCount; i++) {
			_ViewAt(i)->RecordRevertSettings();
			_ViewAt(i)->ShowCurrentSettings();
		}

		fSettingsTypeListView->Invalidate();

		_UpdateButtons();

		Unlock();
	}

	if (IsHidden()) {
		// move to current workspace
		SetWorkspaces(B_CURRENT_WORKSPACE);
	}

	_inherited::Show();
}


void
TrackerSettingsWindow::ShowPage(SettingsPage page)
{
	fSettingsTypeListView->Select(page);
}


SettingsView*
TrackerSettingsWindow::_ViewAt(int32 i)
{
	if (!Lock())
		return NULL;

	SettingsItem* item = dynamic_cast<SettingsItem*>(
		fSettingsTypeListView->ItemAt(i));

	Unlock();

	return item != NULL ? item->View() : NULL;
}


void
TrackerSettingsWindow::_HandleChangedContents()
{
	fSettingsTypeListView->Invalidate();
	_UpdateButtons();

	TrackerSettings().SaveSettings(false);
}


void
TrackerSettingsWindow::_UpdateButtons()
{
	int32 itemCount = fSettingsTypeListView->CountItems();

	bool defaultable = false;
	bool revertable = false;

	for (int32 i = 0; i < itemCount; i++) {
		defaultable |= _ViewAt(i)->IsDefaultable();
		revertable |= _ViewAt(i)->IsRevertable();
	}

	fDefaultsButton->SetEnabled(defaultable);
	fRevertButton->SetEnabled(revertable);
}


void
TrackerSettingsWindow::_HandlePressedDefaultsButton()
{
	int32 itemCount = fSettingsTypeListView->CountItems();

	for (int32 i = 0; i < itemCount; i++) {
		if (_ViewAt(i)->IsDefaultable())
			_ViewAt(i)->SetDefaults();
	}

	_HandleChangedContents();
}


void
TrackerSettingsWindow::_HandlePressedRevertButton()
{
	int32 itemCount = fSettingsTypeListView->CountItems();

	for (int32 i = 0; i < itemCount; i++) {
		if (_ViewAt(i)->IsRevertable())
			_ViewAt(i)->Revert();
	}

	_HandleChangedContents();
}


void
TrackerSettingsWindow::_HandleChangedSettingsView()
{
	int32 currentSelection = fSettingsTypeListView->CurrentSelection();
	if (currentSelection < 0)
		return;

	BView* oldView = fSettingsContainer->ChildAt(0);

	if (oldView != NULL)
		oldView->RemoveSelf();

	SettingsItem* selectedItem = dynamic_cast<SettingsItem*>(
		fSettingsTypeListView->ItemAt(currentSelection));
	if (selectedItem != NULL) {
		BView* view = selectedItem->View();
		view->SetViewColor(renku_card_color());
		view->SetLowColor(renku_card_color());
		adopt_card_color(view);
		view->Hide();
		fSettingsContainer->AddChild(view);
		view->Show();

		const char* subtitle = "";
		switch (currentSelection) {
			case kDesktopSettings:
				subtitle = B_TRANSLATE("Desktop visibility and selection behavior");
				break;
			case kWindowsSettings:
				subtitle = B_TRANSLATE("Windows, navigation, and list appearance");
				break;
			case kSpaceBarSettings:
				subtitle = B_TRANSLATE("Volume space indicators");
				break;
			case kAutomountSettings:
				subtitle = B_TRANSLATE("Automatic disk mounting");
				break;
		}
		static_cast<SettingsHeaderView*>(fHeaderView)->SetPage(
			selectedItem->Text(), subtitle);
	}
}


//	#pragma mark - SettingsItem


SettingsItem::SettingsItem(const char* label, SettingsView* view)
	:
	BStringItem(label),
	fSettingsView(view)
{
}


void
SettingsItem::DrawItem(BView* owner, BRect rect, bool drawEverything)
{
	if (fSettingsView == NULL)
		return;

	bool isRevertable = fSettingsView->IsRevertable();
	bool isSelected = IsSelected();

	owner->SetHighColor(owner->ViewColor());
	owner->SetLowColor(owner->ViewColor());
	owner->FillRect(rect);

	BRect itemFrame = rect.InsetByCopy(3, 2);
	if (isSelected) {
		owner->SetHighColor(renku_accent_color());
		owner->FillRoundRect(itemFrame, 7, 7);
	}

	if (isRevertable)
		owner->SetFont(be_bold_font);
	else
		owner->SetFont(be_plain_font);

	if (isSelected)
		owner->SetHighColor(make_color(255, 255, 255));
	else
		owner->SetHighColor(make_color(38, 38, 35));

	font_height fontHeight;
	owner->GetFontHeight(&fontHeight);
	float baseline = rect.top + ceilf(rect.Height() / 2)
		+ ceilf(fontHeight.ascent / 2) - 1;

	owner->DrawString(Text(), BPoint(itemFrame.left + 10, baseline));

	if (isRevertable) {
		if (isSelected)
			owner->SetHighColor(make_color(255, 236, 222));
		else
			owner->SetHighColor(renku_accent_color());

		BRect indicator(itemFrame.right - 12,
			rect.top + rect.Height() / 2 - 3,
			itemFrame.right - 6,
			rect.top + rect.Height() / 2 + 3);
		owner->FillEllipse(indicator);
	}

	owner->SetFont(be_plain_font);
	owner->SetHighColor(ui_color(B_LIST_ITEM_TEXT_COLOR));
	owner->SetLowColor(owner->ViewColor());
}


void
SettingsItem::Update(BView* owner, const BFont* font)
{
	BStringItem::Update(owner, font);
	SetHeight(32);
}


SettingsView*
SettingsItem::View()
{
	return fSettingsView;
}
