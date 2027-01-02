/*
 * Copyright 2012-2020 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#include <ControlLook.h>

#include <algorithm>
#include <binary_compatibility/Interface.h>
#include <InterfacePrivate.h>


namespace BPrivate {


BControlLook::BControlLook()
	:
	fCachedWorkspace(-1)
{
}


BControlLook::~BControlLook()
{
}


float
BControlLook::ComposeSpacing(float spacing)
{
	if (spacing > B_USE_DEFAULT_SPACING || spacing < B_USE_BORDER_SPACING)
		return spacing;

	return compose_spacing(spacing, be_control_look->DefaultItemSpacing());
}


/*!	What a B_USE_*_SPACING constant stands for with the given item spacing,
	other values are returned as they are. The spacings derived from the item
	spacing are those at 100% scaled, unrounded as they are after a scale
	change. The control look's item spacing is that at the current scale;
	another one is taken as the item spacing at 100% scaled, which is exact
	at whole scales.
*/
float
compose_spacing(float spacing, float itemSpacing)
{
	float scale = 1;
	float itemSpacingAt100 = itemSpacing;
	if (be_control_look != NULL && ui_scale() > 0) {
		const float current = be_control_look->DefaultItemSpacing();
		itemSpacingAt100 = std::max(1.0f, roundf(current / ui_scale()));
		scale = itemSpacing == current
			? ui_scale() : itemSpacing / itemSpacingAt100;
	}

	switch ((int)spacing) {
		case B_USE_DEFAULT_SPACING:
		case B_USE_ITEM_SPACING:
			return itemSpacing;
		case B_USE_HALF_ITEM_SPACING:
			return ceilf(itemSpacingAt100 * 0.5f) * scale;
		case B_USE_WINDOW_SPACING:
			return itemSpacing;
		case B_USE_SMALL_SPACING:
			return ceilf(itemSpacingAt100 * 0.7f) * scale;
		case B_USE_CORNER_SPACING:
			return ceilf(itemSpacingAt100 * 1.272f) * scale;
		case B_USE_BIG_SPACING:
			return ceilf(itemSpacingAt100 * 1.8f) * scale;

		case B_USE_BORDER_SPACING:
			return std::max(1.0f, floorf(itemSpacing / 11.0f));
	}

	return spacing;
}


BSize
BControlLook::ComposeIconSize(int32 size)
{
	const int32 scaled = (int32)(size * ui_scale());
	return BSize(scaled - 1, scaled - 1);
}


bool
BControlLook::ShouldDraw(BView* view, const BRect& rect, const BRect& updateRect)
{
	if (!rect.IsValid())
		return false;

	// What meets the update rect untransformed is drawn without asking for
	// the transform, which costs four server round trips after PopState();
	// if the transform moves it out, the update clips it away anyway.
	if (rect.Intersects(updateRect))
		return true;

	BPoint points[4];
	points[0] = rect.LeftTop();
	points[1] = rect.RightBottom();
	points[2] = rect.LeftBottom();
	points[3] = rect.RightTop();

	view->TransformTo(B_VIEW_COORDINATES).Apply(points, 4);

	BRect dest;
	dest.left = dest.right = points[0].x;
	dest.top = dest.bottom = points[0].y;
	for (int i = 1; i < 4; i++) {
		dest.left = std::min(dest.left, points[i].x);
		dest.right = std::max(dest.right, points[i].x);
		dest.top = std::min(dest.top, points[i].y);
		dest.bottom = std::max(dest.bottom, points[i].y);
	}
	dest.left = floorf(dest.left);
	dest.right = ceilf(dest.right);
	dest.top = floorf(dest.top);
	dest.bottom = ceilf(dest.bottom);

	return dest.Intersects(updateRect);
}


void
BControlLook::DrawLabel(BView* view, const char* label, const BBitmap* icon,
	BRect rect, const BRect& updateRect, const rgb_color& base, uint32 flags,
	const rgb_color* textColor)
{
	DrawLabel(view, label, icon, rect, updateRect, base, flags,
		DefaultLabelAlignment(), textColor);
}


void
BControlLook::GetInsets(frame_type frameType, background_type backgroundType,
	uint32 flags, float& _left, float& _top, float& _right, float& _bottom)
{
	GetFrameInsets(frameType, flags, _left, _top, _right, _bottom);

	float left, top, right, bottom;
	GetBackgroundInsets(backgroundType, flags, left, top, right, bottom);

	_left += left;
	_top += top;
	_right += right;
	_bottom += bottom;
}


float
BControlLook::GetScrollBarWidth(orientation orientation)
{
	// at least the 100% width scaled, which covers a pixel more
	return std::max(ceilf(ComposeSpacing(B_USE_CORNER_SPACING)),
		roundf(15.0f * std::max(1.0f, ui_scale())) - 1);
}


void
BControlLook::SetBackgroundInfo(const BMessage& backgroundInfo)
{
	fBackgroundInfo = backgroundInfo;
	fCachedWorkspace = -1;
}


extern "C" void
B_IF_GCC_2(_ReservedControlLook1__Q28BPrivate12BControlLook,
		_ZN8BPrivate12BControlLook21_ReservedControlLook1Ev)(
	BControlLook* controlLook, BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, border_style borderStyle, uint32 side)
{
	controlLook->DrawTabFrame(view, rect, updateRect, base, flags, borders,
		borderStyle, side);
}


extern "C" void
B_IF_GCC_2(_ReservedControlLook2__Q28BPrivate12BControlLook,
		_ZN8BPrivate12BControlLook21_ReservedControlLook2Ev)(
	BControlLook* controlLook, BView* view, BRect rect,
		const BRect& updateRect, const rgb_color& base, const rgb_color& text,
		uint32 flags, int32 direction, orientation orientation, bool down)
{
	controlLook->DrawScrollBarButton(view, rect, updateRect, base, text,
		flags, direction, orientation, down);
}


extern "C" void
B_IF_GCC_2(_ReservedControlLook3__Q28BPrivate12BControlLook,
		_ZN8BPrivate12BControlLook21_ReservedControlLook3Ev)(
	BControlLook* controlLook, BView* view, BRect rect,
		const BRect& updateRect, const rgb_color& base, uint32 flags,
		int32 direction, orientation orientation, uint32 knobStyle)
{
	controlLook->DrawScrollBarThumb(view, rect, updateRect, base, flags,
		orientation, knobStyle);
}


extern "C" void
B_IF_GCC_2(_ReservedControlLook4__Q28BPrivate12BControlLook,
		_ZN8BPrivate12BControlLook21_ReservedControlLook4Ev)(
	BControlLook* controlLook, BView* view, BRect rect,
		const BRect& updateRect, const rgb_color& base, uint32 flags,
		orientation orientation)
{
	controlLook->DrawScrollBarBorder(view, rect, updateRect, base, flags,
		orientation);
}


extern "C" float
B_IF_GCC_2(_ReservedControlLook5__Q28BPrivate12BControlLook,
		_ZN8BPrivate12BControlLook21_ReservedControlLook5Ev)(
	BControlLook* controlLook, orientation orientation)
{
	return controlLook->GetScrollBarWidth(orientation);
}


void BControlLook::_ReservedControlLook6() {}
void BControlLook::_ReservedControlLook7() {}
void BControlLook::_ReservedControlLook8() {}
void BControlLook::_ReservedControlLook9() {}
void BControlLook::_ReservedControlLook10() {}


// Initialized in InterfaceDefs.cpp
BControlLook* be_control_look = NULL;

} // namespace BPrivate
