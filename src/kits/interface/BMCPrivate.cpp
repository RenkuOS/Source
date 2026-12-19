/*
 * Copyright 2001-2015 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus, superstippi@gmx.de
 *		Marc Flerackers, mflerackers@androme.be
 *		John Scipione, jcipione@gmail.com
 */


#include <BMCPrivate.h>

#include <algorithm>

#include <math.h>

#include <ControlLook.h>
#include <LayoutUtils.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Message.h>
#include <MessageRunner.h>
#include <Window.h>

#include "TextInput.h"


/*!	The room around a menu field's menu bar for its frame: kVMargin at 100%,
	scaled to whole pixels as the frame's lines are, two of them a pixel wide
	at 100%.
*/
float
BPrivate::menu_field_margin()
{
	return std::max(kVMargin, floorf(kVMargin * ui_scale() + 0.001f));
}


//! The room for the pop-up indicator, at the user interface scale.
static float
pop_up_indicator_width()
{
	return roundf(13.0f * ui_scale());
}


#if __GNUC__ == 2


// This is kept only for binary compatibility with BeOS R5. This class was
// used in their BMenuField implementation and we may come across some archived
// BMenuField that needs it.
class _BMCItem_: public BMenuItem {
public:
	_BMCItem_(BMessage* data);
	static BArchivable* Instantiate(BMessage *data);
};


_BMCItem_::_BMCItem_(BMessage* data)
	:
	BMenuItem(data)
{
}


/*static*/ BArchivable*
_BMCItem_::Instantiate(BMessage *data) {
	if (validate_instantiation(data, "_BMCItem_"))
		return new _BMCItem_(data);

	return NULL;
}


#endif


//	#pragma mark - _BMCFilter_


_BMCFilter_::_BMCFilter_(BMenuField* menuField, uint32 what)
	:
	BMessageFilter(B_ANY_DELIVERY, B_ANY_SOURCE, what),
	fMenuField(menuField)
{
}


_BMCFilter_::~_BMCFilter_()
{
}


filter_result
_BMCFilter_::Filter(BMessage* message, BHandler** handler)
{
	if (message->what == B_MOUSE_DOWN) {
		if (BView* view = dynamic_cast<BView*>(*handler)) {
			BPoint point;
			message->FindPoint("be:view_where", &point);
			view->ConvertToParent(&point);
			message->ReplacePoint("be:view_where", point);
			*handler = fMenuField;
		}
	}

	return B_DISPATCH_MESSAGE;
}


//	#pragma mark - _BMCMenuBar_


_BMCMenuBar_::_BMCMenuBar_(BRect frame, bool fixedSize, BMenuField* menuField)
	:
	BMenuBar(frame, "_mc_mb_", B_FOLLOW_LEFT | B_FOLLOW_TOP, B_ITEMS_IN_ROW,
		!fixedSize),
	fMenuField(menuField),
	fFixedSize(fixedSize),
	fShowPopUpMarker(true),
	fIsInside(false)
{
	_Init();
}


_BMCMenuBar_::_BMCMenuBar_(BMenuField* menuField)
	:
	BMenuBar("_mc_mb_", B_ITEMS_IN_ROW),
	fMenuField(menuField),
	fFixedSize(true),
	fShowPopUpMarker(true),
	fIsInside(false)
{
	_Init();
}


_BMCMenuBar_::_BMCMenuBar_(BMessage* data)
	:
	BMenuBar(data),
	fMenuField(NULL),
	fFixedSize(true),
	fShowPopUpMarker(true),
	fIsInside(false)
{
	SetFlags(Flags() | B_FRAME_EVENTS);

	bool resizeToFit;
	if (data->FindBool("_rsize_to_fit", &resizeToFit) == B_OK)
		fFixedSize = !resizeToFit;
}


_BMCMenuBar_::~_BMCMenuBar_()
{
}


//	#pragma mark - _BMCMenuBar_ public methods


BArchivable*
_BMCMenuBar_::Instantiate(BMessage* data)
{
	if (validate_instantiation(data, "_BMCMenuBar_"))
		return new _BMCMenuBar_(data);

	return NULL;
}


void
_BMCMenuBar_::AttachedToWindow()
{
	// A menu bar unarchived from another team's message may be attached
	// without a menu field, or to another kind of view.
	fMenuField = dynamic_cast<BMenuField*>(Parent());

	// Don't cause the KeyMenuBar to change by being attached
	BMenuBar* menuBar = Window()->KeyMenuBar();
	BMenuBar::AttachedToWindow();
	Window()->SetKeyMenuBar(menuBar);

	if (fFixedSize && (Flags() & B_SUPPORTS_LAYOUT) == 0)
		SetResizingMode(B_FOLLOW_LEFT_RIGHT | B_FOLLOW_TOP);

	SetLowUIColor(B_CONTROL_BACKGROUND_COLOR);

	fPreviousWidth = Bounds().Width();
}


void
_BMCMenuBar_::Draw(BRect updateRect)
{
	if ((Flags() & B_SUPPORTS_LAYOUT) == 0 && fMenuField != NULL) {
		if (fFixedSize) {
			// Set the width of the menu bar because the menu bar bounds may have
			// been expanded by the selected menu item.
			ResizeTo(fMenuField->_MenuBarWidth(), Bounds().Height());
		} else {
			// For compatability with BeOS R5:
			//  - Set to the minimum of the menu bar width set by the menu frame
			//    and the selected menu item width.
			//  - Set the height to the preferred height ignoring the height of the
			//    menu field.
			float height;
			BMenuBar::GetPreferredSize(NULL, &height);
			ResizeTo(std::min(Bounds().Width(), fMenuField->_MenuBarWidth()),
				height);
		}
	}

	BRect rect(Bounds());
	uint32 flags = 0;
	if (!IsEnabled())
		flags |= BControlLook::B_DISABLED;
	if (IsFocus())
		flags |= BControlLook::B_FOCUSED;
	if (fIsInside)
		flags |= BControlLook::B_HOVER;

	be_control_look->DrawMenuFieldBackground(this, rect,
		updateRect, LowColor(), fShowPopUpMarker, flags);

	DrawItems(updateRect);
}


void
_BMCMenuBar_::MouseMoved(BPoint where, uint32 code, const BMessage* dragMessage)
{
	bool inside = (code != B_EXITED_VIEW) && Bounds().Contains(where);
	if (inside != fIsInside) {
		fIsInside = inside;
		Invalidate();
	}
}


void
_BMCMenuBar_::FrameResized(float width, float height)
{
	// we need to take care of cleaning up the parent menu field
	float diff = width - fPreviousWidth;
	fPreviousWidth = width;

	if (Window() != NULL && fMenuField != NULL && diff != 0) {
		BRect dirty(fMenuField->Bounds());
		if (diff > 0) {
			// clean up the dirty right border of
			// the menu field when enlarging
			dirty.right = Frame().right + menu_field_margin();
			dirty.left = dirty.right - diff - menu_field_margin() * 2;
			fMenuField->Invalidate(dirty);
		} else if (diff < 0) {
			// clean up the dirty right line of
			// the menu field when shrinking
			dirty.left = Frame().right - menu_field_margin();
			fMenuField->Invalidate(dirty);
		}
	}

	BMenuBar::FrameResized(width, height);
}


void
_BMCMenuBar_::MakeFocus(bool focused)
{
	if (IsFocus() == focused)
		return;

	BMenuBar::MakeFocus(focused);
}


void
_BMCMenuBar_::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_FONTS_UPDATED:
		{
			// the margins follow the font and the scale
			_SetItemMargins();
			BMenuBar::MessageReceived(message);
			break;
		}

		case 'TICK':
		{
			BMenuItem* item = ItemAt(0);

			if (item != NULL && item->Submenu() != NULL
				&& item->Submenu()->Window() != NULL) {
				BMessage message(B_KEY_DOWN);

				message.AddInt8("byte", B_ESCAPE);
				message.AddInt8("key", B_ESCAPE);
				message.AddInt32("modifiers", 0);
				message.AddInt8("raw_char", B_ESCAPE);

				Window()->PostMessage(&message, this, NULL);
			}
		}
		// fall through
		default:
			BMenuBar::MessageReceived(message);
			break;
	}
}


void
_BMCMenuBar_::SetMaxContentWidth(float width)
{
	float left;
	float right;
	GetItemMargins(&left, NULL, &right, NULL);

	BMenuBar::SetMaxContentWidth(width - (left + right));
}


void
_BMCMenuBar_::SetEnabled(bool enabled)
{
	if (fMenuField != NULL)
		fMenuField->SetEnabled(enabled);

	BMenuBar::SetEnabled(enabled);
}


BSize
_BMCMenuBar_::MinSize()
{
	BSize size;
	BMenuBar::GetPreferredSize(&size.width, &size.height);
	if (fShowPopUpMarker) {
		// account for popup indicator + a few pixels margin
		size.width += pop_up_indicator_width();
	}

	const float scale = ui_scale();
	if (scale != 1.0f) {
		// At least as wide as at 100%, scaled, with the menu field's frame
		// around it, as BMenu::_ComputeRowLayout() and the above have it.
		BFont font;
		GetFont(&font);
		font.SetSize(font.Size() / scale);
		const float spacing100
			= roundf(be_control_look->DefaultLabelSpacing() / scale);
		const float popUp100 = fShowPopUpMarker ? 13.0f : 0.0f;
		float width100 = popUp100;
		for (int32 i = 0; i < CountItems(); i++) {
			const char* label = ItemAt(i)->Label();
			width100 += ceilf(label != NULL ? font.StringWidth(label) : 0)
				+ spacing100 * 2 + popUp100 + 1;
		}
		size.width = std::max(size.width,
			scale_layout_size(width100 + kVMargin * 2)
				- menu_field_margin() * 2);
	}

	return BLayoutUtils::ComposeSize(ExplicitMinSize(), size);
}


BSize
_BMCMenuBar_::MaxSize()
{
	// The maximum width of a normal BMenuBar is unlimited, but we want it
	// limited.
	BSize size;
	BMenuBar::GetPreferredSize(&size.width, &size.height);

	return BLayoutUtils::ComposeSize(ExplicitMaxSize(), size);
}


//	#pragma mark - _BMCMenuBar_ private methods


void
_BMCMenuBar_::_Init()
{
	SetFlags(Flags() | B_FRAME_EVENTS | B_FULL_UPDATE_ON_RESIZE);
	SetBorder(B_BORDER_CONTENTS);

	_SetItemMargins();
}


/*!	Sets the item margins from the plain font, which the menu bar uses, and
	the user interface scale. With the scale above 1, the top and bottom
	margins grow so that the menu field is as high as at 100%, scaled.
*/
void
_BMCMenuBar_::_SetItemMargins()
{
	// as set by BMenuBar::_InitItemMargins()
	const float topBottom = be_plain_font->Size() / 6.0f;

	// TODO: Fix content location properly. This is just a quick fix to
	// make the BMenuField label and the super-item of the BMenuBar
	// align vertically.
	float top = topBottom + 1;
	float bottom = topBottom - 1;

	const float scale = ui_scale();
	if (scale != 1.0f) {
		// the height as in BMenu::_ComputeRowLayout()
		BFont font(be_plain_font);
		float height = _RowHeight(font, top, bottom);

		font.SetSize(font.Size() / scale);
		const float topBottom100 = font.Size() / 6.0f;
		const float height100 = _RowHeight(font, topBottom100 + 1,
			topBottom100 - 1);
		const float extra = scale_layout_size(height100 + kVMargin * 2)
			- menu_field_margin() * 2 - height;
		if (extra > 0) {
			top += ceilf(extra / 2);
			bottom += extra - ceilf(extra / 2);
		}
	}

	const float spacing = be_control_look->DefaultLabelSpacing();
	SetItemMargins(spacing, top, spacing
		+ (fShowPopUpMarker ? pop_up_indicator_width() : 0), bottom);
}


/*!	Returns the height of a row of items in \a font with the given \a top
	and \a bottom margins, as BMenu::_ComputeRowLayout() works it out.
*/
/*static*/ float
_BMCMenuBar_::_RowHeight(const BFont& font, float top, float bottom)
{
	font_height fontHeight;
	font.GetHeight(&fontHeight);
	return std::max(ceilf(fontHeight.ascent + fontHeight.descent + top
		+ bottom), ceilf(fontHeight.ascent + fontHeight.descent
			+ fontHeight.leading) + top + bottom);
}
