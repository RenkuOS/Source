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


#include "Navigator.h"

#include <Catalog.h>
#include <ControlLook.h>
#include <InterfaceDefs.h>
#include <Messenger.h>
#include <SpaceLayoutItem.h>
#include <TextControl.h>
#include <Window.h>

#include "Bitmaps.h"
#include "Commands.h"
#include "FSUtils.h"
#include "PoseView.h"
#include "Tracker.h"
#include "TrackerSettings.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Navigator"


namespace BPrivate {

static const int32 kMaxHistory = 32;

static const float kViewModeControlWidth = 86.0f;
static const float kViewModeControlHeight = 22.0f;


// Small segmented control for the three view modes Tracker actually
// implements. The glyphs are drawn directly so no new bitmap resources
// are needed; the control intentionally uses the same grey chrome as
// the rest of the window.
class ViewModeControl : public BView {
public:
	ViewModeControl(BHandler* target)
		:
		BView("ViewModeControl", B_WILL_DRAW),
		fViewMode(kListMode)
	{
		fTarget.SetTo(target);
		SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
		SetLowColor(ui_color(B_PANEL_BACKGROUND_COLOR));
		SetExplicitMinSize(BSize(kViewModeControlWidth,
			kViewModeControlHeight));
		SetExplicitPreferredSize(BSize(kViewModeControlWidth,
			kViewModeControlHeight));
		SetExplicitMaxSize(BSize(kViewModeControlWidth,
			kViewModeControlHeight));
		SetToolTip(B_TRANSLATE("View mode"));
	}


	void SetTarget(BHandler* target)
	{
		fTarget.SetTo(target);
	}


	void SetViewMode(uint32 viewMode)
	{
		if (viewMode == fViewMode)
			return;
		fViewMode = viewMode;
		Invalidate();
	}


	virtual void Draw(BRect)
	{
		BRect bounds = Bounds();
		rgb_color panelColor = ui_color(B_PANEL_BACKGROUND_COLOR);
		rgb_color activeColor = tint_color(panelColor, B_LIGHTEN_1_TINT);
		rgb_color borderColor = tint_color(panelColor, B_DARKEN_2_TINT);
		rgb_color glyphColor = ui_color(B_PANEL_TEXT_COLOR);

		SetLowColor(panelColor);
		FillRect(bounds, B_SOLID_LOW);

		float segmentWidth = bounds.Width() / 3.0f;
		static const uint32 kModes[] = { kIconMode, kMiniIconMode, kListMode };

		for (int32 segment = 0; segment < 3; segment++) {
			BRect frame(bounds.left + segment * segmentWidth, bounds.top,
				segment == 2 ? bounds.right
					: bounds.left + (segment + 1) * segmentWidth,
				bounds.bottom);

			if (fViewMode == kModes[segment]) {
				SetLowColor(activeColor);
				FillRect(frame, B_SOLID_LOW);
			}

			SetHighColor(borderColor);
			if (segment > 0) {
				StrokeLine(BPoint(frame.left, frame.top),
					BPoint(frame.left, frame.bottom));
			}

			_DrawGlyph(frame, kModes[segment], glyphColor);
		}

		SetHighColor(borderColor);
		StrokeRect(bounds);
	}


	virtual void MouseDown(BPoint where)
	{
		if (!Bounds().Contains(where) || !fTarget.IsValid()) {
			BView::MouseDown(where);
			return;
		}

		int32 segment = (int32)(where.x / (Bounds().Width() / 3.0f));
		if (segment < 0)
			segment = 0;
		if (segment > 2)
			segment = 2;

		static const uint32 kModes[] = { kIconMode, kMiniIconMode, kListMode };
		uint32 mode = kModes[segment];
		if (mode != fViewMode)
			fTarget.SendMessage(mode);
	}


	virtual BSize MinSize()
	{
		return BSize(kViewModeControlWidth, kViewModeControlHeight);
	}


	virtual BSize PreferredSize()
	{
		return BSize(kViewModeControlWidth, kViewModeControlHeight);
	}


	virtual BSize MaxSize()
	{
		return BSize(kViewModeControlWidth, kViewModeControlHeight);
	}

private:
	void _DrawGlyph(BRect frame, uint32 mode, rgb_color color)
	{
		SetHighColor(color);

		float centerX = (frame.left + frame.right) / 2.0f;
		float centerY = (frame.top + frame.bottom) / 2.0f;

		switch (mode) {
			case kIconMode:
			{
				float size = 4.0f;
				float gap = 2.0f;
				float left = centerX - size - gap / 2.0f;
				float top = centerY - size - gap / 2.0f;
				for (int32 y = 0; y < 2; y++) {
					for (int32 x = 0; x < 2; x++) {
						FillRect(BRect(left + x * (size + gap),
							top + y * (size + gap),
							left + x * (size + gap) + size,
							top + y * (size + gap) + size), B_SOLID_HIGH);
					}
				}
				break;
			}

			case kMiniIconMode:
			{
				float size = 2.0f;
				float gap = 2.0f;
				float left = centerX - (3.0f * size + 2.0f * gap) / 2.0f;
				float top = centerY - (3.0f * size + 2.0f * gap) / 2.0f;
				for (int32 y = 0; y < 3; y++) {
					for (int32 x = 0; x < 3; x++) {
						FillRect(BRect(left + x * (size + gap),
							top + y * (size + gap),
							left + x * (size + gap) + size,
							top + y * (size + gap) + size), B_SOLID_HIGH);
					}
				}
				break;
			}

			case kListMode:
			{
				float width = 15.0f;
				float left = centerX - width / 2.0f;
				float top = centerY - 5.0f;
				for (int32 row = 0; row < 3; row++) {
					float y = top + row * 5.0f;
					FillRect(BRect(left, y, left + 2.0f, y + 2.0f),
						B_SOLID_HIGH);
					StrokeLine(BPoint(left + 5.0f, y + 1.0f),
						BPoint(left + width, y + 1.0f));
				}
				break;
			}
		}
	}

	uint32 fViewMode;
	BMessenger fTarget;
};

}


//	#pragma mark - BNavigator


BNavigator::BNavigator(const Model* model)
	:
	BToolBar(),
	fBackHistory(8),
	fForwHistory(8),
	fViewModeControl(NULL),
	fModernPresentation(false)
{
	// Get initial path
	model->GetPath(&fPath);

	fLocation = new BTextControl("Location", "", "",
		new BMessage(kNavigatorCommandLocation));
	fLocation->SetDivider(0);
	fModernGlue = BSpaceLayoutItem::CreateGlue();
	fModernGlue->SetVisible(false);

	GroupLayout()->SetInsets(0.0f, 0.0f, B_USE_HALF_ITEM_INSETS, 1.0f);
		// 1px bottom inset used for border

	// Needed to draw the bottom border
	SetFlags(Flags() | B_WILL_DRAW);
}


BNavigator::~BNavigator()
{
}


void
BNavigator::AttachedToWindow()
{
	BToolBar::AttachedToWindow();

	const BRect iconRect(BPoint(0, 0),
		be_control_look->ComposeIconSize(20));

	// Set up toolbar items
	BBitmap* bmpBack = new BBitmap(iconRect, B_RGBA32);
	GetTrackerResources()->GetIconResource(R_ResBackNav, B_MINI_ICON, bmpBack);
	AddAction(kNavigatorCommandBackward, this, bmpBack);
	SetActionEnabled(kNavigatorCommandBackward, false);
	delete bmpBack;

	BBitmap* bmpForw = new BBitmap(iconRect, B_RGBA32);
	GetTrackerResources()->GetIconResource(R_ResForwNav, B_MINI_ICON, bmpForw);
	AddAction(kNavigatorCommandForward, this, bmpForw);
	SetActionEnabled(kNavigatorCommandForward, false);
	delete bmpForw;

	BBitmap* bmpUp = new BBitmap(iconRect, B_RGBA32);
	GetTrackerResources()->GetIconResource(R_ResUpNav, B_MINI_ICON, bmpUp);
	AddAction(kNavigatorCommandUp, this, bmpUp);
	SetActionEnabled(kNavigatorCommandUp, false);
	delete bmpUp;

	GroupLayout()->AddItem(fModernGlue);

	fViewModeControl = new ViewModeControl(Window() != NULL
		? Window()->PoseView() : NULL);
	fViewModeControl->Hide();
	AddView(fViewModeControl);
	if (Window() != NULL)
		fViewModeControl->SetTarget(Window()->PoseView());

	AddView(fLocation);
	fLocation->SetTarget(this);

	SetModernPresentation(TrackerSettings().ModernWindowStyle());
}


void
BNavigator::AllAttached()
{
	// Inital setup of widget states
	UpdateLocation(0, kActionSet);
	if (Window() != NULL && Window()->PoseView() != NULL)
		UpdateViewMode(Window()->PoseView()->ViewMode());
}


void
BNavigator::Draw(BRect updateRect)
{
	// Draw a 1px bottom border, like BMenuBar
	BRect rect(Bounds());
	rgb_color base = LowColor();
	uint32 flags = 0;

	be_control_look->DrawBorder(this, rect, updateRect, base,
		B_PLAIN_BORDER, flags, BControlLook::B_BOTTOM_BORDER);

	_inherited::Draw(rect & updateRect);
}


void
BNavigator::ResetLocation(const Model* model)
{
	if (model != NULL)
		model->GetPath(&fPath);

	fBackHistory.MakeEmpty();
	fForwHistory.MakeEmpty();
	UpdateLocation(NULL, kActionSet);
}


void
BNavigator::UpdateViewMode(uint32 viewMode)
{
	if (fViewModeControl != NULL)
		fViewModeControl->SetViewMode(viewMode);
}


void
BNavigator::SetModernPresentation(bool modern)
{
	if (modern == fModernPresentation)
		return;
	fModernPresentation = modern;

	// In modern windows the navigator is the compact toolbar: history
	// plus view modes. The classic location entry and Up button remain
	// available only in the classic navigator presentation.
	SetActionVisible(kNavigatorCommandUp, !modern);

	if (fViewModeControl != NULL) {
		if (modern && fViewModeControl->IsHidden())
			fViewModeControl->Show();
		else if (!modern && !fViewModeControl->IsHidden())
			fViewModeControl->Hide();
	}

	if (fLocation != NULL) {
		if (modern)
			fLocation->Hide();
		else
			fLocation->Show();
	}

	if (fModernGlue != NULL)
		fModernGlue->SetVisible(modern);
	InvalidateLayout();
}


void
BNavigator::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kNavigatorCommandBackward:
			GoBackward((modifiers() & B_OPTION_KEY) == B_OPTION_KEY);
			break;

		case kNavigatorCommandForward:
			GoForward((modifiers() & B_OPTION_KEY) == B_OPTION_KEY);
			break;

		case kNavigatorCommandUp:
			GoUp((modifiers() & B_OPTION_KEY) == B_OPTION_KEY);
			break;

		case kNavigatorCommandLocation:
			GoTo();
			break;

		case kNavigatorCommandSetFocus:
			fLocation->MakeFocus();
			break;

		default:
		{
			// Catch any dropped refs and try to switch to this new directory
			entry_ref ref;
			if (message->FindRef("refs", &ref) == B_OK) {
				BMessage message(kSwitchDirectory);
				BEntry entry(&ref, true);
				if (!entry.IsDirectory()) {
					entry.GetRef(&ref);
					BPath path(&ref);
					path.GetParent(&path);
					get_ref_for_path(path.Path(), &ref);
				}
				message.AddRef("refs", &ref);
				message.AddInt32("action", kActionSet);
				Window()->PostMessage(&message);
			}
		}
	}
}


void
BNavigator::GoBackward(bool option)
{
	int32 itemCount = fBackHistory.CountItems();
	if (itemCount >= 2 && fBackHistory.ItemAt(itemCount - 2)) {
		BEntry entry;
		if (entry.SetTo(fBackHistory.ItemAt(itemCount - 2)->Path()) == B_OK)
			SendNavigationMessage(kActionBackward, &entry, option);
	}
}


void
BNavigator::GoForward(bool option)
{
	if (fForwHistory.CountItems() >= 1) {
		BEntry entry;
		if (entry.SetTo(fForwHistory.LastItem()->Path()) == B_OK)
			SendNavigationMessage(kActionForward, &entry, option);
	}
}


void
BNavigator::GoUp(bool option)
{
	BEntry entry;
	if (entry.SetTo(fPath.Path()) == B_OK) {
		BEntry parentEntry;
		if (entry.GetParent(&parentEntry) == B_OK) {
			SendNavigationMessage(kActionUp, &parentEntry, option);
		}
	}
}


void
BNavigator::SendNavigationMessage(NavigationAction action, BEntry* entry,
	bool option)
{
	entry_ref ref;

	if (entry->GetRef(&ref) == B_OK) {
		BMessage message;
		message.AddRef("refs", &ref);
		message.AddInt32("action", action);

		// get the node of this folder for selecting it in the new location
		const node_ref* nodeRef;
		if (Window() && Window()->TargetModel())
			nodeRef = Window()->TargetModel()->NodeRef();
		else
			nodeRef = NULL;

		// if the option key was held down, open in new window (send message
		// to be_app) otherwise send message to this window. TTracker
		// (be_app) understands nodeRefToSlection, BContainerWindow doesn't,
		// so we have to select the item manually
		if (option) {
			message.what = B_REFS_RECEIVED;
			if (nodeRef != NULL) {
				message.AddData("nodeRefToSelect", B_RAW_TYPE, nodeRef,
					sizeof(node_ref));
			}
			be_app->PostMessage(&message);
		} else {
			message.what = kSwitchDirectory;
			Window()->PostMessage(&message);
			UnlockLooper();
				// This is to prevent a dead-lock situation.
				// SelectChildInParentSoon() eventually locks the
				// TaskLoop::fLock. Later, when StandAloneTaskLoop::Run()
				// runs, it also locks TaskLoop::fLock and subsequently
				// locks this window's looper. Therefore we can't call
				// SelectChildInParentSoon with our Looper locked,
				// because we would get different orders of locking
				// (thus the risk of dead-locking).
				//
				// Todo: Change the locking behaviour of
				// StandAloneTaskLoop::Run() and subsequently called
				// functions.
			if (nodeRef != NULL) {
				TTracker* tracker = dynamic_cast<TTracker*>(be_app);
				if (tracker != NULL)
					tracker->SelectChildInParentSoon(&ref, nodeRef);
			}

			LockLooper();
		}
	}
}


void
BNavigator::GoTo()
{
	BString pathname = fLocation->Text();

	if (pathname.Compare("") == 0)
		pathname = "/";

	BEntry entry;
	entry_ref ref;

	if (entry.SetTo(pathname.String()) == B_OK
		&& entry.GetRef(&ref) == B_OK) {
		BMessage message(kSwitchDirectory);
		message.AddRef("refs", &ref);
		message.AddInt32("action", kActionLocation);
		Window()->PostMessage(&message);
	} else {
		BPath path;

		if (Window() && Window()->TargetModel()) {
			Window()->TargetModel()->GetPath(&path);
			fLocation->SetText(path.Path());
		}
	}
}


void
BNavigator::UpdateLocation(const Model* newmodel, int32 action)
{
	if (newmodel)
		newmodel->GetPath(&fPath);

	// Modify history according to commands
	switch (action) {
		case kActionBackward:
			fForwHistory.AddItem(fBackHistory.RemoveItemAt(
				fBackHistory.CountItems() - 1));
			break;

		case kActionForward:
			fBackHistory.AddItem(fForwHistory.RemoveItemAt(
				fForwHistory.CountItems() - 1));
			break;

		case kActionUpdatePath:
			break;

		default:
			fForwHistory.MakeEmpty();
			fBackHistory.AddItem(new BPath(fPath));

			while (fBackHistory.CountItems() > kMaxHistory)
				fBackHistory.RemoveItem(fBackHistory.FirstItem(), true);
			break;
	}

	// Enable Up button when there is any parent
	BEntry entry;
	if (entry.SetTo(fPath.Path()) == B_OK) {
		BEntry parentEntry;
		bool enable = entry.GetParent(&parentEntry) == B_OK;
		SetActionEnabled(kNavigatorCommandUp, enable);
	}

	// Enable history buttons if history contains something
	SetActionEnabled(kNavigatorCommandForward, fForwHistory.CountItems() > 0);
	SetActionEnabled(kNavigatorCommandBackward, fBackHistory.CountItems() > 1);

	// Avoid loss of selection and cursor position
	if (action != kActionLocation)
		fLocation->SetText(fPath.Path());
}
