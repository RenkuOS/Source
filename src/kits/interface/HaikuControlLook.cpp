/*
 * Copyright 2009, Stephan Aßmus <superstippi@gmx.de>
 * Copyright 2012-2020 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus, superstippi@gmx.de
 *		John Scipione, jscipione@gmail.com
 */


#include <HaikuControlLook.h>

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>

#include <Bitmap.h>
#include <Control.h>
#include <GradientLinear.h>
#include <LayoutUtils.h>
#include <Region.h>
#include <Shape.h>
#include <String.h>
#include <TabView.h>
#include <View.h>
#include <Window.h>
#include <WindowPrivate.h>


namespace BPrivate {

static const float kHoverTintFactor = 0.85;

static const int32 kButtonPopUpIndicatorWidth = B_USE_ITEM_SPACING;

// how far apart in brightness a label's color and background have to be to read
static const int32 kMinLabelContrast = 80;

static const rgb_color kBlack = { 0, 0, 0, 255 };
static const rgb_color kWhite = { 255, 255, 255, 255 };


/*!	How many pixels across each pixel of the look at 100% is drawn: the user
	interface scale, rounded to a whole number so that lines stay sharp. At
	200% a 1-pixel line is drawn 2 pixels wide. Used for marks: arrows,
	knobs, hash marks and separators.
*/
static int32
pixel_unit()
{
	return (int32)std::max(1.0f, roundf(ui_scale()));
}


/*!	How many pixels wide the line of a frame that is \a index pixels in from
	the edge at 100% is drawn: each ends where its 100% pixel ends scaled,
	rounded down. A frame then is as wide as the room the frame insets leave
	for it, and its lines are whole pixels: at 150% an outer edge and a frame
	line are 1 and 2 pixels wide, at 200% both are 2.
*/
static int32
line_width(int32 index)
{
	const float scale = std::max(1.0f, ui_scale());
	// a little slack, so that 3 * 1.25 doesn't round down to 3.74999
	return (int32)(floorf((index + 1) * scale + 0.001f)
		- floorf(index * scale + 0.001f));
}


//!	A length of the look at 100%, a radius for example, at the scale.
static float
scaled(float value)
{
	const float scale = ui_scale();
	if (scale <= 1.0f)
		return value;
	return roundf(value * scale);
}


/*!	Draws the frame lines of HaikuControlLook::_DrawFrame(), each \a width
	pixels wide, and insets \a rect by them. Each pixel at 100% becomes a
	block \a width pixels square, the corners included, so that a frame at
	200% is the 100% frame doubled.
*/
static void
draw_frame(BView* view, BRect& rect, const rgb_color& left,
	const rgb_color& top, const rgb_color& right, const rgb_color& bottom,
	uint32 borders, int32 width)
{
	view->BeginLineArray(4 * width);

	if ((borders & BControlLook::B_LEFT_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.left, rect.bottom),
				BPoint(rect.left, rect.top), left);
			rect.left++;
		}
	}
	if ((borders & BControlLook::B_TOP_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.left, rect.top),
				BPoint(rect.right, rect.top), top);
			rect.top++;
		}
	}
	if ((borders & BControlLook::B_RIGHT_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.right, rect.top),
				BPoint(rect.right, rect.bottom), right);
			rect.right--;
		}
	}
	if ((borders & BControlLook::B_BOTTOM_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.left, rect.bottom),
				BPoint(rect.right, rect.bottom), bottom);
			rect.bottom--;
		}
	}

	view->EndLineArray();
}


/*!	As above, with the right top and left bottom corners in colors of their
	own, as HaikuControlLook::_DrawFrame() with six colors draws them.
*/
static void
draw_frame(BView* view, BRect& rect, const rgb_color& left,
	const rgb_color& top, const rgb_color& right, const rgb_color& bottom,
	const rgb_color& rightTop, const rgb_color& leftBottom, uint32 borders,
	int32 width)
{
	view->BeginLineArray(6 * width);

	if ((borders & BControlLook::B_TOP_BORDER) != 0) {
		const float cornerLeft = rect.right - width + 1;
		for (int32 i = 0; i < width; i++) {
			if ((borders & BControlLook::B_RIGHT_BORDER) != 0) {
				view->AddLine(BPoint(rect.left, rect.top),
					BPoint(cornerLeft - 1, rect.top), top);
				view->AddLine(BPoint(cornerLeft, rect.top),
					BPoint(rect.right, rect.top), rightTop);
			} else {
				view->AddLine(BPoint(rect.left, rect.top),
					BPoint(rect.right, rect.top), top);
			}
			rect.top++;
		}
	}

	if ((borders & BControlLook::B_LEFT_BORDER) != 0) {
		const float cornerTop = rect.bottom - width + 1;
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.left, rect.top),
				BPoint(rect.left, cornerTop - 1), left);
			view->AddLine(BPoint(rect.left, cornerTop),
				BPoint(rect.left, rect.bottom), leftBottom);
			rect.left++;
		}
	}

	if ((borders & BControlLook::B_BOTTOM_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.left, rect.bottom),
				BPoint(rect.right, rect.bottom), bottom);
			rect.bottom--;
		}
	}

	if ((borders & BControlLook::B_RIGHT_BORDER) != 0) {
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(rect.right, rect.bottom),
				BPoint(rect.right, rect.top), right);
			rect.right--;
		}
	}

	view->EndLineArray();
}


/*!	Draws the recessed outer edge of HaikuControlLook's frames in the given
	edge colors, \a width pixels wide.
*/
static void
draw_outer_recessed_frame(BView* view, BRect& rect,
	const rgb_color& edgeShadowColor, const rgb_color& edgeLightColor,
	uint32 flags, uint32 borders, int32 width)
{
	if ((flags & BControlLook::B_BLEND_FRAME) != 0) {
		// assumes the background has already been painted
		drawing_mode oldDrawingMode = view->DrawingMode();
		view->SetDrawingMode(B_OP_ALPHA);

		draw_frame(view, rect, edgeShadowColor, edgeShadowColor,
			edgeLightColor, edgeLightColor, borders, width);

		view->SetDrawingMode(oldDrawingMode);
	} else {
		draw_frame(view, rect, edgeShadowColor, edgeShadowColor,
			edgeLightColor, edgeLightColor, borders, width);
	}
}



// the rounded corner helpers, with rings of a given width
static void draw_round_bar_corner(BView* view, BRect& rect,
	const rgb_color& edgeLightColor, const rgb_color& edgeShadowColor,
	const rgb_color& frameLightColor, const rgb_color& frameShadowColor,
	const rgb_color& fillLightColor, const rgb_color& fillShadowColor,
	float leftInset, float topInset, float rightInset, float bottomInset,
	orientation orientation, int32 edgeWidth, int32 frameWidth);
static void draw_round_corner_frame_left_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor, int32 edgeWidth,
	int32 frameWidth);
static void draw_round_corner_background_left_top(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient, int32 width);
static void draw_round_corner_frame_right_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeTopColor, const rgb_color& edgeRightColor,
	const rgb_color& frameTopColor, const rgb_color& frameRightColor,
	int32 edgeWidth, int32 frameWidth);
static void draw_round_corner_background_right_top(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelTopColor,
	const rgb_color& bevelRightColor, const BGradientLinear& fillGradient,
	int32 width);
static void draw_round_corner_frame_left_bottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeLeftColor, const rgb_color& edgeBottomColor,
	const rgb_color& frameLeftColor, const rgb_color& frameBottomColor,
	int32 edgeWidth, int32 frameWidth);
static void draw_round_corner_background_left_bottom(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelLeftColor,
	const rgb_color& bevelBottomColor, const BGradientLinear& fillGradient,
	int32 width);
static void draw_round_corner_frame_right_bottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor, int32 edgeWidth,
	int32 frameWidth);
static void draw_round_corner_background_right_bottom(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient, int32 width);


HaikuControlLook::HaikuControlLook()
	:
	fCachedOutline(false)
{
	BControlLook* outer = NULL;
	memcpy(_reserved, &outer, sizeof(outer));
}


/*!	Creates a default look that sends its calls to its own virtual methods,
	and reads the background info, from \a outer instead of itself. A look
	add-on that wraps the default look passes itself, so its overrides are
	also used inside the default look's composite drawing.
*/
HaikuControlLook::HaikuControlLook(BControlLook* outer)
	:
	fCachedOutline(false)
{
	// Kept in BControlLook's reserved space rather than a member of its
	// own, so that HaikuControlLook keeps its size for looks that still
	// subclass it.
	memcpy(_reserved, &outer, sizeof(outer));
}


HaikuControlLook::~HaikuControlLook()
{
}


BAlignment
HaikuControlLook::DefaultLabelAlignment() const
{
	return BAlignment(B_ALIGN_LEFT, B_ALIGN_VERTICAL_CENTER);
}


float
HaikuControlLook::DefaultLabelSpacing() const
{
	// the spacing at 100%, scaled and rounded to whole pixels
	return roundf(6.0f * ui_scale());
}


float
HaikuControlLook::DefaultItemSpacing() const
{
	// the spacing at 100%, scaled, so that it is twice as large at 200%
	return roundf(ceilf(10.2f) * ui_scale());
}


uint32
HaikuControlLook::Flags(BControl* control) const
{
	uint32 flags = B_IS_CONTROL;

	if (!control->IsEnabled())
		flags |= B_DISABLED;

	if (control->IsFocus() && control->Window() != NULL
		&& control->Window()->IsActive()) {
		flags |= B_FOCUSED;
	}

	switch (control->Value()) {
		case B_CONTROL_ON:
			flags |= B_ACTIVATED;
			break;
		case B_CONTROL_PARTIALLY_ON:
			flags |= B_PARTIALLY_ACTIVATED;
			break;
	}

	if (control->Parent() != NULL
		&& (control->Parent()->Flags() & B_DRAW_ON_CHILDREN) != 0) {
		// In this constellation, assume we want to render the control
		// against the already existing view contents of the parent view.
		flags |= B_BLEND_FRAME;
	}

	return flags;
}


// #pragma mark -


void
HaikuControlLook::DrawButtonFrame(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, const rgb_color& background, uint32 flags,
	uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, 0.0f, 0.0f, 0.0f, 0.0f, base,
		background, flags, borders);
}


void
HaikuControlLook::DrawButtonFrame(BView* view, BRect& rect, const BRect& updateRect,
	float radius, const rgb_color& base, const rgb_color& background, uint32 flags,
	uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, radius, radius, radius, radius,
		base, background, flags, borders);
}


void
HaikuControlLook::DrawButtonFrame(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	const rgb_color& background, uint32 flags,
	uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, leftTopRadius, rightTopRadius,
		leftBottomRadius, rightBottomRadius, base, background,
		flags, borders);
}


void
HaikuControlLook::DrawButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, 0.0f, 0.0f, 0.0f, 0.0f,
		base, false, flags, borders, orientation);
}


void
HaikuControlLook::DrawButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, float radius, const rgb_color& base, uint32 flags,
	uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, radius, radius, radius,
		radius, base, false, flags, borders, orientation);
}


void
HaikuControlLook::DrawButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	uint32 flags, uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, leftTopRadius,
		rightTopRadius, leftBottomRadius, rightBottomRadius, base, false, flags,
		borders, orientation);
}


void
HaikuControlLook::DrawMenuBarBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// the surface edges

	// colors
	float topTint;
	float bottomTint;

	if ((flags & B_ACTIVATED) != 0) {
		rgb_color bevelColor1 = tint_color(base, 1.40);
		rgb_color bevelColor2 = tint_color(base, 1.25);

		topTint = 1.25;
		bottomTint = 1.20;

		draw_frame(view, rect,
			bevelColor1, bevelColor1,
			bevelColor2, bevelColor2,
			borders & B_TOP_BORDER, line_width(0));
	} else {
		rgb_color cornerColor = tint_color(base, 0.9);
		rgb_color bevelColorTop = tint_color(base, 0.5);
		rgb_color bevelColorLeft = tint_color(base, 0.7);
		rgb_color bevelColorRightBottom = tint_color(base, 1.08);

		topTint = 0.69;
		bottomTint = 1.03;

		draw_frame(view, rect,
			bevelColorLeft, bevelColorTop,
			bevelColorRightBottom, bevelColorRightBottom,
			cornerColor, cornerColor,
			borders, line_width(0));
	}

	// draw surface top
	_FillGradient(view, rect, base, topTint, bottomTint);
}


void
HaikuControlLook::DrawMenuFieldFrame(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base,
	const rgb_color& background, uint32 flags, uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, 0.0f, 0.0f, 0.0f, 0.0f, base,
		background, flags, borders);
}


void
HaikuControlLook::DrawMenuFieldFrame(BView* view, BRect& rect,
	const BRect& updateRect, float radius, const rgb_color& base,
	const rgb_color& background, uint32 flags, uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, radius, radius, radius, radius,
		base, background, flags, borders);
}


void
HaikuControlLook::DrawMenuFieldFrame(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius,
	float rightTopRadius, float leftBottomRadius,
	float rightBottomRadius, const rgb_color& base,
	const rgb_color& background, uint32 flags, uint32 borders)
{
	_DrawButtonFrame(view, rect, updateRect, leftTopRadius, rightTopRadius,
		leftBottomRadius, rightBottomRadius, base, background,
		flags, borders);
}


void
HaikuControlLook::DrawMenuFieldBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, bool popupIndicator,
	uint32 flags)
{
	_DrawMenuFieldBackgroundOutside(view, rect, updateRect,
		0.0f, 0.0f, 0.0f, 0.0f, base, popupIndicator, flags);
}


void
HaikuControlLook::DrawMenuFieldBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	_DrawMenuFieldBackgroundInside(view, rect, updateRect,
		0.0f, 0.0f, 0.0f, 0.0f, base, flags, borders);
}


void
HaikuControlLook::DrawMenuFieldBackground(BView* view, BRect& rect,
	const BRect& updateRect, float radius, const rgb_color& base,
	bool popupIndicator, uint32 flags)
{
	_DrawMenuFieldBackgroundOutside(view, rect, updateRect, radius, radius,
		radius, radius, base, popupIndicator, flags);
}


void
HaikuControlLook::DrawMenuFieldBackground(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	bool popupIndicator, uint32 flags)
{
	_DrawMenuFieldBackgroundOutside(view, rect, updateRect, leftTopRadius,
		rightTopRadius, leftBottomRadius, rightBottomRadius, base,
		popupIndicator, flags);
}


void
HaikuControlLook::DrawMenuBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// inner bevel colors
	rgb_color bevelLightColor;
	rgb_color bevelShadowColor;

	if ((flags & B_DISABLED) != 0) {
		bevelLightColor = tint_color(base, 0.80);
		bevelShadowColor = tint_color(base, 1.07);
	} else {
		bevelLightColor = tint_color(base, 0.6);
		bevelShadowColor = tint_color(base, 1.12);
	}

	// draw inner bevel
	draw_frame(view, rect,
		bevelLightColor, bevelLightColor,
		bevelShadowColor, bevelShadowColor,
		borders, line_width(0));

	// draw surface top
	view->SetHighColor(base);
	view->FillRect(rect);
}


void
HaikuControlLook::DrawMenuItemBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// surface edges
	float topTint;
	float bottomTint;
	rgb_color selectedColor = base;

	if ((flags & B_ACTIVATED) != 0) {
		topTint = 0.9;
		bottomTint = 1.05;
	} else if ((flags & B_DISABLED) != 0) {
		topTint = 0.80;
		bottomTint = 1.07;
	} else {
		topTint = 0.6;
		bottomTint = 1.12;
	}

	rgb_color bevelLightColor = tint_color(selectedColor, topTint);
	rgb_color bevelShadowColor = tint_color(selectedColor, bottomTint);

	// draw surface edges
	draw_frame(view, rect,
		bevelLightColor, bevelLightColor,
		bevelShadowColor, bevelShadowColor,
		borders, line_width(0));

	// draw surface top
	view->SetLowColor(selectedColor);
//	_FillGradient(view, rect, selectedColor, topTint, bottomTint);
	_FillGradient(view, rect, selectedColor, bottomTint, topTint);
}


void
HaikuControlLook::DrawStatusBar(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, const rgb_color& barColor, float progressPosition)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);
	const rgb_color edgeBase = tint_color(base, 0.6);
	draw_outer_recessed_frame(view, rect, _EdgeColor(edgeBase, true, 0),
		_EdgeColor(edgeBase, false, 0), 0, B_ALL_BORDERS, edgeWidth);

	// colors
	rgb_color dark1BorderColor = tint_color(base, 1.3);
	rgb_color dark2BorderColor = tint_color(base, 1.2);
	rgb_color dark1FilledBorderColor = tint_color(barColor, 1.20);
	rgb_color dark2FilledBorderColor = tint_color(barColor, 1.45);

	BRect filledRect(rect);
	filledRect.right = progressPosition - 1;

	BRect nonfilledRect(rect);
	nonfilledRect.left = progressPosition;

	bool filledSurface = filledRect.Width() > 0;
	bool nonfilledSurface = nonfilledRect.Width() > 0;

	if (filledSurface) {
		draw_frame(view, filledRect,
			dark1FilledBorderColor, dark1FilledBorderColor,
			dark2FilledBorderColor, dark2FilledBorderColor, B_ALL_BORDERS,
			frameWidth);

		_FillGlossyGradient(view, filledRect, barColor, 0.55, 0.68, 0.76, 0.90);
	}

	if (nonfilledSurface) {
		draw_frame(view, nonfilledRect, dark1BorderColor, dark1BorderColor,
			dark2BorderColor, dark2BorderColor,
			B_TOP_BORDER | B_BOTTOM_BORDER | B_RIGHT_BORDER, frameWidth);

		if (nonfilledRect.left < nonfilledRect.right) {
			// shadow from fill bar, or left border
			rgb_color leftBorder = dark1BorderColor;
			if (filledSurface)
				leftBorder = tint_color(base, 0.50);
			view->SetHighColor(leftBorder);
			for (int32 i = 0; i < frameWidth
					&& nonfilledRect.left < nonfilledRect.right; i++) {
				view->StrokeLine(nonfilledRect.LeftTop(),
					nonfilledRect.LeftBottom());
				nonfilledRect.left++;
			}
		}

		_FillGradient(view, nonfilledRect, base, 0.25, 0.06);
	}
}


void
HaikuControlLook::DrawCheckBox(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, uint32 flags)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color dark1BorderColor;
	rgb_color dark2BorderColor;
	rgb_color navigationColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);

	if ((flags & B_DISABLED) != 0) {
		draw_outer_recessed_frame(view, rect, _EdgeColor(base, true, flags),
			_EdgeColor(base, false, flags), flags, B_ALL_BORDERS, edgeWidth);

		dark1BorderColor = tint_color(base, 1.15);
		dark2BorderColor = tint_color(base, 1.15);
	} else if ((flags & B_CLICKED) != 0) {
		dark1BorderColor = tint_color(base, 1.50);
		dark2BorderColor = tint_color(base, 1.48);

		draw_frame(view, rect,
			dark1BorderColor, dark1BorderColor,
			dark2BorderColor, dark2BorderColor, B_ALL_BORDERS, edgeWidth);

		dark2BorderColor = dark1BorderColor;
	} else {
		draw_outer_recessed_frame(view, rect, _EdgeColor(base, true, flags),
			_EdgeColor(base, false, flags), flags, B_ALL_BORDERS, edgeWidth);

		dark1BorderColor = tint_color(base, 1.40);
		dark2BorderColor = tint_color(base, 1.38);
	}

	if ((flags & B_FOCUSED) != 0) {
		dark1BorderColor = navigationColor;
		dark2BorderColor = navigationColor;
	}

	draw_frame(view, rect,
		dark1BorderColor, dark1BorderColor,
		dark2BorderColor, dark2BorderColor, B_ALL_BORDERS, frameWidth);

	if ((flags & B_DISABLED) != 0)
		_FillGradient(view, rect, base, 0.4, 0.2);
	else
		_FillGradient(view, rect, base, 0.15, 0.0);

	rgb_color markColor;
	if (_RadioButtonAndCheckBoxMarkColor(base, markColor, flags)) {
		view->PushState();
		view->SetHighColor(markColor);

		BFont font;
		view->GetFont(&font);
		float inset = std::max(2.0f, roundf(font.Size() / 6));
		rect.InsetBy(inset, inset);

		float penSize = std::max(1.0f, ceilf(rect.Width() / 3.5f));
		if (penSize > 1.0f && fmodf(penSize, 2.0f) == 0.0f) {
			// Tweak ends to "include" the pixel at the index,
			// we need to do this in order to produce results like R5,
			// where coordinates were inclusive
			rect.right++;
			rect.bottom++;
		}

		view->SetDrawingMode(B_OP_OVER);
		view->SetPenSize(penSize);
		if (flags & B_PARTIALLY_ACTIVATED) {
			float x1 = rect.left;
			float x2 = rect.right;
			float y = (rect.top + rect.bottom) / 2;
			view->StrokeLine(BPoint(x1, y), BPoint(x2,y));
		} else {
			view->StrokeLine(rect.LeftTop(), rect.RightBottom());
			view->StrokeLine(rect.LeftBottom(), rect.RightTop());
		}
		view->PopState();
	}
}


void
HaikuControlLook::DrawRadioButton(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, uint32 flags)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color borderColor;
	rgb_color bevelLight;
	rgb_color bevelShadow;
	rgb_color navigationColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);

	if ((flags & B_DISABLED) != 0) {
		borderColor = tint_color(base, 1.15);
		bevelLight = base;
		bevelShadow = base;
	} else if ((flags & B_CLICKED) != 0) {
		borderColor = tint_color(base, 1.50);
		bevelLight = borderColor;
		bevelShadow = borderColor;
	} else {
		borderColor = tint_color(base, 1.45);
		bevelLight = tint_color(base, 0.55);
		bevelShadow = tint_color(base, 1.11);
	}

	if ((flags & B_FOCUSED) != 0) {
		borderColor = navigationColor;
	}

	BGradientLinear bevelGradient;
	bevelGradient.AddColor(bevelShadow, 0);
	bevelGradient.AddColor(bevelLight, 255);
	bevelGradient.SetStart(rect.LeftTop());
	bevelGradient.SetEnd(rect.RightBottom());

	view->FillEllipse(rect, bevelGradient);
	rect.InsetBy(line_width(0), line_width(0));

	bevelGradient.MakeEmpty();
	bevelGradient.AddColor(borderColor, 0);
	bevelGradient.AddColor(tint_color(borderColor, 0.8), 255);
	view->FillEllipse(rect, bevelGradient);
	rect.InsetBy(line_width(1), line_width(1));

	float topTint;
	float bottomTint;
	if ((flags & B_DISABLED) != 0) {
		topTint = 0.4;
		bottomTint = 0.2;
	} else {
		topTint = 0.15;
		bottomTint = 0.0;
	}

	BGradientLinear gradient;
	_MakeGradient(gradient, rect, base, topTint, bottomTint);
	view->FillEllipse(rect, gradient);

	rgb_color markColor;
	if (_RadioButtonAndCheckBoxMarkColor(base, markColor, flags)) {
		view->SetHighColor(markColor);
		BFont font;
		view->GetFont(&font);
		float inset = roundf(font.Size() / 4);
		rect.InsetBy(inset, inset);
		view->FillEllipse(rect);
	}
}


void
HaikuControlLook::DrawScrollBarBorder(BView* view, BRect rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	bool isEnabled = (flags & B_DISABLED) == 0;
	bool isFocused = (flags & B_FOCUSED) != 0;

	view->SetHighColor(tint_color(base, B_DARKEN_2_TINT));

	// stroke a line around the entire scrollbar, as wide as the border the
	// scroll bar leaves for it at the scale
	// take care of border highlighting, scroll target is focus view
	const int32 width = line_width(0);
	if (isEnabled && isFocused) {
		rgb_color borderColor = view->HighColor();
		rgb_color highlightColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);

		view->BeginLineArray(4 * width);

		// each line's end pixels as blocks of the width, as at 100%
		BRect outer = rect;
		for (int32 i = 0; i < width; i++) {
			view->AddLine(BPoint(outer.left + width, rect.bottom),
				BPoint(outer.right, rect.bottom), borderColor);
			view->AddLine(BPoint(rect.right, outer.top + width),
				BPoint(rect.right, outer.bottom - width), borderColor);

			if (orientation == B_HORIZONTAL) {
				view->AddLine(BPoint(rect.left, outer.top + width),
					BPoint(rect.left, outer.bottom), borderColor);
			} else {
				view->AddLine(BPoint(rect.left, outer.top),
					BPoint(rect.left, outer.bottom), highlightColor);
			}

			if (orientation == B_HORIZONTAL) {
				view->AddLine(BPoint(outer.left, rect.top),
					BPoint(outer.right, rect.top), highlightColor);
			} else {
				view->AddLine(BPoint(outer.left + width, rect.top),
					BPoint(outer.right, rect.top), borderColor);
			}

			rect.InsetBy(1, 1);
		}

		view->EndLineArray();
	} else {
		for (int32 i = 0; i < width; i++) {
			view->StrokeRect(rect);
			rect.InsetBy(1, 1);
		}
	}

	view->PopState();
}


void
HaikuControlLook::DrawScrollBarButton(BView* view, BRect rect,
	const BRect& updateRect, const rgb_color& base, const rgb_color& text,
	uint32 flags, int32 direction, orientation orientation, bool down)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	view->PushState();

	// clip to button
	view->ClipToRect(rect);

	bool isEnabled = (flags & B_DISABLED) == 0;

	rgb_color buttonColor = isEnabled ? base : tint_color(base, B_LIGHTEN_1_TINT);
	_Outer()->DrawButtonBackground(view, rect, updateRect, buttonColor, flags,
		BControlLook::B_ALL_BORDERS, orientation);

	// undo the background's bevel inset
	rect.InsetBy(-line_width(2), -line_width(2));
	rgb_color textColor = isEnabled ? text : tint_color(text, B_LIGHTEN_1_TINT);
	_Outer()->DrawArrowShape(view, rect, updateRect, textColor, direction, flags,
		1);

	// revert clipping constraints
	view->PopState();
}

void
HaikuControlLook::DrawScrollBarBackground(BView* view, BRect& rect1,
	BRect& rect2, const BRect& updateRect, const rgb_color& base, uint32 flags,
	orientation orientation)
{
	_Outer()->DrawScrollBarBackground(view, rect1, updateRect, base, flags,
		orientation);
	_Outer()->DrawScrollBarBackground(view, rect2, updateRect, base, flags,
		orientation);
}


void
HaikuControlLook::DrawScrollBarBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	bool isEnabled = (flags & B_DISABLED) == 0;

	// fill background, we'll draw arrows and thumb on top
	view->SetDrawingMode(B_OP_COPY);

	float gradient1Tint;
	float gradient2Tint;
	float darkEdge1Tint;
	float darkEdge2Tint;
	float shadowTint;

	if (isEnabled) {
		gradient1Tint = 1.10;
		gradient2Tint = 1.05;
		darkEdge1Tint = B_DARKEN_3_TINT;
		darkEdge2Tint = B_DARKEN_2_TINT;
		shadowTint = gradient1Tint;
	} else {
		gradient1Tint = 0.9;
		gradient2Tint = 0.8;
		darkEdge1Tint = B_DARKEN_2_TINT;
		darkEdge2Tint = B_DARKEN_2_TINT;
		shadowTint = gradient1Tint;
	}

	rgb_color darkEdge1 = tint_color(base, darkEdge1Tint);
	rgb_color darkEdge2 = tint_color(base, darkEdge2Tint);
	rgb_color shadow = tint_color(base, shadowTint);

	const int32 edgeWidth = line_width(0);
	const int32 shadowWidth = line_width(1);

	if (orientation == B_HORIZONTAL) {
		// dark vertical line on left edge
		if (rect.Width() > 0) {
			view->SetHighColor(darkEdge1);
			for (int32 i = 0; i < edgeWidth && rect.Width() > 0; i++) {
				view->StrokeLine(rect.LeftTop(), rect.LeftBottom());
				rect.left++;
			}
		}
		// dark vertical line on right edge
		if (rect.Width() >= 0) {
			view->SetHighColor(darkEdge2);
			for (int32 i = 0; i < edgeWidth && rect.Width() >= 0; i++) {
				view->StrokeLine(rect.RightTop(), rect.RightBottom());
				rect.right--;
			}
		}
		// vertical shadow line after left edge
		if (rect.Width() >= 0) {
			view->SetHighColor(shadow);
			for (int32 i = 0; i < shadowWidth && rect.Width() >= 0; i++) {
				view->StrokeLine(rect.LeftTop(), rect.LeftBottom());
				rect.left++;
			}
		}
		// fill
		if (rect.Width() >= 0) {
			_FillGradient(view, rect, base, gradient1Tint, gradient2Tint,
				orientation);
		}
	} else {
		// dark vertical line on top edge
		if (rect.Height() > 0) {
			view->SetHighColor(darkEdge1);
			for (int32 i = 0; i < edgeWidth && rect.Height() > 0; i++) {
				view->StrokeLine(rect.LeftTop(), rect.RightTop());
				rect.top++;
			}
		}
		// dark vertical line on bottom edge
		if (rect.Height() >= 0) {
			view->SetHighColor(darkEdge2);
			for (int32 i = 0; i < edgeWidth && rect.Height() >= 0; i++) {
				view->StrokeLine(rect.LeftBottom(), rect.RightBottom());
				rect.bottom--;
			}
		}
		// horizontal shadow line after top edge
		if (rect.Height() >= 0) {
			view->SetHighColor(shadow);
			for (int32 i = 0; i < shadowWidth && rect.Height() >= 0; i++) {
				view->StrokeLine(rect.LeftTop(), rect.RightTop());
				rect.top++;
			}
		}
		// fill
		if (rect.Height() >= 0) {
			_FillGradient(view, rect, base, gradient1Tint, gradient2Tint,
				orientation);
		}
	}

	view->PopState();
}


void
HaikuControlLook::DrawScrollBarThumb(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	orientation orientation, uint32 knobStyle)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	// flags
	bool isEnabled = (flags & B_DISABLED) == 0;

	// colors
	rgb_color thumbColor = ui_color(B_SCROLL_BAR_THUMB_COLOR);
	const float bgTint = 1.06;

	rgb_color light, dark, dark1, dark2;
	if (isEnabled) {
		light = tint_color(base, B_LIGHTEN_MAX_TINT);
		dark = tint_color(base, B_DARKEN_3_TINT);
		dark1 = tint_color(base, B_DARKEN_1_TINT);
		dark2 = tint_color(base, B_DARKEN_2_TINT);
	} else {
		light = tint_color(base, B_LIGHTEN_MAX_TINT);
		dark = tint_color(base, B_DARKEN_2_TINT);
		dark1 = tint_color(base, B_LIGHTEN_2_TINT);
		dark2 = tint_color(base, B_LIGHTEN_1_TINT);
	}

	// draw thumb over background
	view->SetDrawingMode(B_OP_OVER);
	view->SetHighColor(dark1);

	const int32 unit = pixel_unit();

	// draw scroll thumb
	if (isEnabled) {
		// fill the clickable surface of the thumb
		_Outer()->DrawButtonBackground(view, rect, updateRect, thumbColor, 0,
			B_ALL_BORDERS, orientation);
	} else {
		// thumb bevel
		draw_frame(view, rect, light, light, dark2, dark2, B_ALL_BORDERS,
			line_width(0));

		// thumb fill
		view->SetHighColor(dark1);
		view->FillRect(rect);
	}

	// draw knob style
	if (knobStyle != B_KNOB_NONE) {
		rgb_color knobLight = isEnabled
			? tint_color(thumbColor, B_LIGHTEN_MAX_TINT)
			: tint_color(dark1, bgTint);
		rgb_color knobDark = isEnabled
			? tint_color(thumbColor, 1.22)
			: tint_color(knobLight, B_DARKEN_1_TINT);

		if (knobStyle == B_KNOB_DOTS) {
			// draw dots on the scroll bar thumb
			float hcenter = rect.left + roundf(rect.Width() / 2);
			float vmiddle = rect.top + roundf(rect.Height() / 2);
			BRect knob(hcenter - unit, vmiddle - unit, hcenter + unit - 1,
				vmiddle + unit - 1);

			if (orientation == B_HORIZONTAL) {
				view->SetHighColor(knobDark);
				view->FillRect(knob);
				view->SetHighColor(knobLight);
				view->FillRect(knob.OffsetByCopy(unit, unit));

				float spacer = rect.Height();

				if (rect.left + 3 * unit < hcenter - spacer) {
					view->SetHighColor(knobDark);
					view->FillRect(knob.OffsetByCopy(-spacer, 0));
					view->SetHighColor(knobLight);
					view->FillRect(knob.OffsetByCopy(-spacer + unit, unit));
				}

				if (rect.right - 3 * unit > hcenter + spacer) {
					view->SetHighColor(knobDark);
					view->FillRect(knob.OffsetByCopy(spacer, 0));
					view->SetHighColor(knobLight);
					view->FillRect(knob.OffsetByCopy(spacer + unit, unit));
				}
			} else {
				// B_VERTICAL
				view->SetHighColor(knobDark);
				view->FillRect(knob);
				view->SetHighColor(knobLight);
				view->FillRect(knob.OffsetByCopy(unit, unit));

				float spacer = rect.Width();

				if (rect.top + 3 * unit < vmiddle - spacer) {
					view->SetHighColor(knobDark);
					view->FillRect(knob.OffsetByCopy(0, -spacer));
					view->SetHighColor(knobLight);
					view->FillRect(knob.OffsetByCopy(unit, -spacer + unit));
				}

				if (rect.bottom - 3 * unit > vmiddle + spacer) {
					view->SetHighColor(knobDark);
					view->FillRect(knob.OffsetByCopy(0, spacer));
					view->SetHighColor(knobLight);
					view->FillRect(knob.OffsetByCopy(unit, spacer + unit));
				}
			}
		} else if (knobStyle == B_KNOB_LINES) {
			// draw lines on the scroll bar thumb, each a pixel at 100%
			static const int32 kDarkOffsets[] = { -3, 0, 3 };
			static const int32 kLightOffsets[] = { -2, 1, 4 };

			view->BeginLineArray(6 * unit);
			for (int32 i = 0; i < 3; i++) {
				for (int32 j = 0; j < unit; j++) {
					if (orientation == B_HORIZONTAL) {
						float middle = rect.left + rect.Width() / 2;
						float top = rect.top + 2 * unit;
						float bottom = rect.bottom - 2 * unit;
						float dark = middle + kDarkOffsets[i] * unit + j;
						float light = middle + kLightOffsets[i] * unit + j;
						view->AddLine(BPoint(dark, top), BPoint(dark, bottom),
							knobDark);
						view->AddLine(BPoint(light, top),
							BPoint(light, bottom), knobLight);
					} else {
						// B_VERTICAL
						float middle = rect.top + rect.Height() / 2;
						float left = rect.left + 2 * unit;
						float right = rect.right - 2 * unit;
						float dark = middle + kDarkOffsets[i] * unit + j;
						float light = middle + kLightOffsets[i] * unit + j;
						view->AddLine(BPoint(left, dark), BPoint(right, dark),
							knobDark);
						view->AddLine(BPoint(left, light),
							BPoint(right, light), knobLight);
					}
				}
			}
			view->EndLineArray();
		}
	}

	view->PopState();
}


void
HaikuControlLook::DrawScrollViewFrame(BView* view, BRect& rect,
	const BRect& updateRect, BRect verticalScrollBarFrame,
	BRect horizontalScrollBarFrame, const rgb_color& base,
	border_style borderStyle, uint32 flags, uint32 _borders)
{
	// calculate scroll corner rect before messing with the "rect"
	BRect scrollCornerFillRect(rect.right, rect.bottom,
		rect.right, rect.bottom);

	if (horizontalScrollBarFrame.IsValid())
		scrollCornerFillRect.left = horizontalScrollBarFrame.right + 1;

	if (verticalScrollBarFrame.IsValid())
		scrollCornerFillRect.top = verticalScrollBarFrame.bottom + 1;

	if (borderStyle == B_NO_BORDER) {
		if (scrollCornerFillRect.IsValid()) {
			view->SetHighColor(base);
			view->FillRect(scrollCornerFillRect);
		}
		return;
	}

	bool excludeScrollCorner = borderStyle == B_FANCY_BORDER
		&& horizontalScrollBarFrame.IsValid()
		&& verticalScrollBarFrame.IsValid();

	uint32 borders = _borders;
	if (excludeScrollCorner) {
		rect.bottom = horizontalScrollBarFrame.top;
		rect.right = verticalScrollBarFrame.left;
		borders &= ~(B_RIGHT_BORDER | B_BOTTOM_BORDER);
	}

	rgb_color scrollbarFrameColor = tint_color(base, B_DARKEN_2_TINT);
	rgb_color edgeLightColor = _EdgeColor(base, false, flags);
	rgb_color edgeShadowColor = _EdgeColor(base, true, flags);

	// the lines as wide as the border BScrollView leaves for them at the
	// scale: a fancy border's outer edge and frame line, or a plain frame
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = borderStyle == B_FANCY_BORDER
		? line_width(1) : line_width(0);

	if (borderStyle == B_FANCY_BORDER) {
		draw_outer_recessed_frame(view, rect, edgeShadowColor,
			edgeLightColor, flags, borders, edgeWidth);
	}

	if ((flags & B_FOCUSED) != 0) {
		rgb_color focusColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);
		draw_frame(view, rect, focusColor, focusColor, focusColor, focusColor,
			borders, frameWidth);
	} else {
		draw_frame(view, rect, scrollbarFrameColor, scrollbarFrameColor,
			scrollbarFrameColor, scrollbarFrameColor, borders, frameWidth);
	}

	if (excludeScrollCorner) {
		// the scroll bars lie the frame line's width inside the border
		horizontalScrollBarFrame.InsetBy(-frameWidth, -frameWidth);
		// do not overdraw the top edge
		horizontalScrollBarFrame.top += frameWidth + 1;
		borders = _borders;
		borders &= ~B_TOP_BORDER;
		draw_outer_recessed_frame(view, horizontalScrollBarFrame,
			edgeShadowColor, edgeLightColor, flags, borders, edgeWidth);
		draw_frame(view, horizontalScrollBarFrame, scrollbarFrameColor,
			scrollbarFrameColor, scrollbarFrameColor, scrollbarFrameColor,
			borders, frameWidth);

		verticalScrollBarFrame.InsetBy(-frameWidth, -frameWidth);
		// do not overdraw the left edge
		verticalScrollBarFrame.left += frameWidth + 1;
		borders = _borders;
		borders &= ~B_LEFT_BORDER;
		draw_outer_recessed_frame(view, verticalScrollBarFrame,
			edgeShadowColor, edgeLightColor, flags, borders, edgeWidth);
		draw_frame(view, verticalScrollBarFrame, scrollbarFrameColor,
			scrollbarFrameColor, scrollbarFrameColor, scrollbarFrameColor,
			borders, frameWidth);

		// exclude recessed frame
		scrollCornerFillRect.top += frameWidth;
		scrollCornerFillRect.left += frameWidth;
	}

	if (scrollCornerFillRect.IsValid()) {
		view->SetHighColor(base);
		view->FillRect(scrollCornerFillRect);
	}
}


void
HaikuControlLook::DrawArrowShape(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 direction,
	uint32 flags, float tint)
{
	BPoint tri1, tri2, tri3;
	float hInset = rect.Width() / 3;
	float vInset = rect.Height() / 3;
	rect.InsetBy(hInset, vInset);

	switch (direction) {
		case B_LEFT_ARROW:
			tri1.Set(rect.right, rect.top);
			tri2.Set(rect.right - rect.Width() / 1.33,
				(rect.top + rect.bottom + 1) / 2);
			tri3.Set(rect.right, rect.bottom + 1);
			break;
		case B_RIGHT_ARROW:
			tri1.Set(rect.left + 1, rect.bottom + 1);
			tri2.Set(rect.left + 1 + rect.Width() / 1.33,
				(rect.top + rect.bottom + 1) / 2);
			tri3.Set(rect.left + 1, rect.top);
			break;
		case B_UP_ARROW:
			tri1.Set(rect.left, rect.bottom);
			tri2.Set((rect.left + rect.right + 1) / 2,
				rect.bottom - rect.Height() / 1.33);
			tri3.Set(rect.right + 1, rect.bottom);
			break;
		case B_DOWN_ARROW:
		default:
			tri1.Set(rect.left, rect.top + 1);
			tri2.Set((rect.left + rect.right + 1) / 2,
				rect.top + 1 + rect.Height() / 1.33);
			tri3.Set(rect.right + 1, rect.top + 1);
			break;
		case B_LEFT_UP_ARROW:
			tri1.Set(rect.left, rect.bottom);
			tri2.Set(rect.left, rect.top);
			tri3.Set(rect.right - 1, rect.top);
			break;
		case B_RIGHT_UP_ARROW:
			tri1.Set(rect.left + 1, rect.top);
			tri2.Set(rect.right, rect.top);
			tri3.Set(rect.right, rect.bottom);
			break;
		case B_RIGHT_DOWN_ARROW:
			tri1.Set(rect.right, rect.top);
			tri2.Set(rect.right, rect.bottom);
			tri3.Set(rect.left + 1, rect.bottom);
			break;
		case B_LEFT_DOWN_ARROW:
			tri1.Set(rect.right - 1, rect.bottom);
			tri2.Set(rect.left, rect.bottom);
			tri3.Set(rect.left, rect.top);
			break;
	}

	BShape arrowShape;
	arrowShape.MoveTo(tri1);
	arrowShape.LineTo(tri2);
	arrowShape.LineTo(tri3);

	if ((flags & B_DISABLED) != 0)
		tint = (tint + B_NO_TINT + B_NO_TINT) / 3;

	view->SetHighColor(tint_color(base, tint));

	float penSize = view->PenSize();
	drawing_mode mode = view->DrawingMode();

	view->MovePenTo(BPoint(0, 0));

	view->SetPenSize(ceilf(hInset / 2.0));
	view->SetDrawingMode(B_OP_OVER);
	view->StrokeShape(&arrowShape);

	view->SetPenSize(penSize);
	view->SetDrawingMode(mode);
}


rgb_color
HaikuControlLook::SliderBarColor(const rgb_color& base)
{
	return tint_color(ui_color(B_PANEL_BACKGROUND_COLOR), B_DARKEN_1_TINT);
}


void
HaikuControlLook::DrawSliderBar(BView* view, BRect rect, const BRect& updateRect,
	const rgb_color& base, rgb_color leftFillColor, rgb_color rightFillColor,
	float sliderScale, uint32 flags, orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// separate the bar in two sides
	float sliderPosition;
	BRect leftBarSide = rect;
	BRect rightBarSide = rect;

	if (orientation == B_HORIZONTAL) {
		sliderPosition = floorf(rect.left + 2 + (rect.Width() - 2)
			* sliderScale);
		leftBarSide.right = sliderPosition - 1;
		rightBarSide.left = sliderPosition;
	} else {
		// NOTE: position is reverse of coords
		sliderPosition = floorf(rect.top + 2 + (rect.Height() - 2)
			* (1.0 - sliderScale));
		leftBarSide.top = sliderPosition;
		rightBarSide.bottom = sliderPosition - 1;
	}

	view->PushState();
	view->ClipToRect(leftBarSide);
	_Outer()->DrawSliderBar(view, rect, updateRect, base, leftFillColor, flags,
		orientation);
	view->PopState();

	view->PushState();
	view->ClipToRect(rightBarSide);
	_Outer()->DrawSliderBar(view, rect, updateRect, base, rightFillColor, flags,
		orientation);
	view->PopState();
}


void
HaikuControlLook::DrawSliderBar(BView* view, BRect rect, const BRect& updateRect,
	const rgb_color& base, rgb_color fillColor, uint32 flags,
	orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// separate the rect into corners
	BRect leftCorner(rect);
	BRect rightCorner(rect);
	BRect barRect(rect);

	if (orientation == B_HORIZONTAL) {
		leftCorner.right = leftCorner.left + leftCorner.Height();
		rightCorner.left = rightCorner.right - rightCorner.Height();
		barRect.left += ceilf(barRect.Height() / 2);
		barRect.right -= ceilf(barRect.Height() / 2);
	} else {
		leftCorner.bottom = leftCorner.top + leftCorner.Width();
		rightCorner.top = rightCorner.bottom - rightCorner.Width();
		barRect.top += ceilf(barRect.Width() / 2);
		barRect.bottom -= ceilf(barRect.Width() / 2);
	}

	// fill the background for the corners, exclude the middle bar for now
	view->PushState();
	view->ClipToRect(rect);
	view->ClipToInverseRect(barRect);

	if ((flags & B_BLEND_FRAME) == 0) {
		view->SetHighColor(base);
		view->FillRect(rect);
	}

	// figure out the tints to be used
	float edgeLightTint;
	float edgeShadowTint;
	float frameLightTint;
	float frameShadowTint;
	float fillLightTint;
	float fillShadowTint;
	uint8 edgeLightAlpha;
	uint8 edgeShadowAlpha;
	uint8 frameLightAlpha;
	uint8 frameShadowAlpha;

	if ((flags & B_DISABLED) != 0) {
		edgeLightTint = 1.0;
		edgeShadowTint = 1.0;
		frameLightTint = 1.20;
		frameShadowTint = 1.25;
		fillLightTint = 0.9;
		fillShadowTint = 1.05;
		edgeLightAlpha = 12;
		edgeShadowAlpha = 12;
		frameLightAlpha = 40;
		frameShadowAlpha = 45;

		fillColor.red = uint8(fillColor.red * 0.4 + base.red * 0.6);
		fillColor.green = uint8(fillColor.green * 0.4 + base.green * 0.6);
		fillColor.blue = uint8(fillColor.blue * 0.4 + base.blue * 0.6);
	} else {
		edgeLightTint = 0.65;
		edgeShadowTint = 1.07;
		frameLightTint = 1.40;
		frameShadowTint = 1.50;
		fillLightTint = 0.8;
		fillShadowTint = 1.1;
		edgeLightAlpha = 15;
		edgeShadowAlpha = 15;
		frameLightAlpha = 92;
		frameShadowAlpha = 107;
	}

	rgb_color edgeLightColor;
	rgb_color edgeShadowColor;
	rgb_color frameLightColor;
	rgb_color frameShadowColor;
	rgb_color fillLightColor = tint_color(fillColor, fillLightTint);
	rgb_color fillShadowColor = tint_color(fillColor, fillShadowTint);

	drawing_mode oldMode = view->DrawingMode();

	if ((flags & B_BLEND_FRAME) != 0) {
		edgeLightColor = (rgb_color){ 255, 255, 255, edgeLightAlpha };
		edgeShadowColor = (rgb_color){ 0, 0, 0, edgeShadowAlpha };
		frameLightColor = (rgb_color){ 0, 0, 0, frameLightAlpha };
		frameShadowColor = (rgb_color){ 0, 0, 0, frameShadowAlpha };

		view->SetDrawingMode(B_OP_ALPHA);
	} else {
		edgeLightColor = tint_color(base, edgeLightTint);
		edgeShadowColor = tint_color(base, edgeShadowTint);
		frameLightColor = tint_color(fillColor, frameLightTint);
		frameShadowColor = tint_color(fillColor, frameShadowTint);
	}

	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);

	if (ShouldDraw(view, leftCorner, updateRect)) {
		if (orientation == B_HORIZONTAL) {
			draw_round_bar_corner(view, leftCorner, edgeLightColor,
				edgeShadowColor, frameLightColor, frameShadowColor,
				fillLightColor, fillShadowColor, 1.0, 1.0, 0.0, -1.0,
				orientation, edgeWidth, frameWidth);
		} else {
			draw_round_bar_corner(view, leftCorner, edgeLightColor,
				edgeShadowColor, frameLightColor, frameShadowColor,
				fillLightColor, fillShadowColor, 1.0, 1.0, -1.0, 0.0,
				orientation, edgeWidth, frameWidth);
		}
	}
	if (ShouldDraw(view, rightCorner, updateRect)) {
		if (orientation == B_HORIZONTAL) {
			draw_round_bar_corner(view, rightCorner, edgeLightColor,
				edgeShadowColor, frameLightColor, frameShadowColor,
				fillLightColor, fillShadowColor, 0.0, 1.0, -1.0, -1.0,
				orientation, edgeWidth, frameWidth);
		} else {
			draw_round_bar_corner(view, rightCorner, edgeLightColor,
				edgeShadowColor, frameLightColor, frameShadowColor,
				fillLightColor, fillShadowColor, 1.0, 0.0, -1.0, -1.0,
				orientation, edgeWidth, frameWidth);
		}
	}

	view->PopState();
	if ((flags & B_BLEND_FRAME) != 0)
		view->SetDrawingMode(B_OP_ALPHA);

	if (orientation == B_HORIZONTAL) {
		draw_frame(view, barRect, edgeShadowColor, edgeShadowColor,
			edgeLightColor, edgeLightColor, B_TOP_BORDER | B_BOTTOM_BORDER,
			edgeWidth);
		draw_frame(view, barRect, frameShadowColor, frameShadowColor,
			frameLightColor, frameLightColor, B_TOP_BORDER | B_BOTTOM_BORDER,
			frameWidth);
	} else {
		draw_frame(view, barRect, edgeShadowColor, edgeShadowColor,
			edgeLightColor, edgeLightColor, B_LEFT_BORDER | B_RIGHT_BORDER,
			edgeWidth);
		draw_frame(view, barRect, frameShadowColor, frameShadowColor,
			frameLightColor, frameLightColor, B_LEFT_BORDER | B_RIGHT_BORDER,
			frameWidth);
	}

	view->SetDrawingMode(oldMode);

	_FillGradient(view, barRect, fillColor, fillShadowTint, fillLightTint,
		orientation);
}


void
HaikuControlLook::DrawSliderThumb(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, uint32 flags, orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// figure out frame color
	rgb_color frameLightColor;
	rgb_color frameShadowColor;
	rgb_color shadowColor = (rgb_color){ 0, 0, 0, 60 };

	if ((flags & B_FOCUSED) != 0) {
		// focused
		frameLightColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);
		frameShadowColor = frameLightColor;
	} else {
		// figure out the tints to be used
		float frameLightTint;
		float frameShadowTint;

		if ((flags & B_DISABLED) != 0) {
			frameLightTint = 1.30;
			frameShadowTint = 1.35;
			shadowColor.alpha = 30;
		} else {
			frameLightTint = 1.6;
			frameShadowTint = 1.65;
		}

		frameLightColor = tint_color(base, frameLightTint);
		frameShadowColor = tint_color(base, frameShadowTint);
	}

	const int32 unit = pixel_unit();

	BRect originalRect(rect);
	rect.right -= unit;
	rect.bottom -= unit;

	view->PushState();

	draw_frame(view, rect, frameLightColor, frameLightColor,
		frameShadowColor, frameShadowColor, B_ALL_BORDERS, line_width(1));

	flags &= ~B_ACTIVATED;
	_Outer()->DrawButtonBackground(view, rect, updateRect, base, flags);

	// thumb shadow
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetHighColor(shadowColor);
	originalRect.left += unit;
	originalRect.top += unit;
	for (int32 i = 0; i < unit; i++) {
		view->StrokeLine(originalRect.LeftBottom(),
			originalRect.RightBottom());
		originalRect.bottom--;
	}
	for (int32 i = 0; i < unit; i++) {
		view->StrokeLine(originalRect.RightTop(), originalRect.RightBottom());
		originalRect.right--;
	}

	// thumb edge, a dark and a light line in the middle
	if (orientation == B_HORIZONTAL) {
		rect.InsetBy(0, floorf(rect.Height() / 4));
		rect.left = floorf((rect.left + rect.right + 1 - unit) / 2);
		shadowColor = tint_color(base, B_DARKEN_2_TINT);
		shadowColor.alpha = 128;
		rgb_color lightColor = tint_color(base, B_LIGHTEN_2_TINT);
		lightColor.alpha = 128;
		for (int32 i = 0; i < unit; i++) {
			view->SetHighColor(shadowColor);
			view->StrokeLine(BPoint(rect.left + i, rect.top),
				BPoint(rect.left + i, rect.bottom));
			view->SetHighColor(lightColor);
			view->StrokeLine(BPoint(rect.left + unit + i, rect.top),
				BPoint(rect.left + unit + i, rect.bottom));
		}
	} else {
		rect.InsetBy(floorf(rect.Width() / 4), 0);
		rect.top = floorf((rect.top + rect.bottom + 1 - unit) / 2);
		shadowColor = tint_color(base, B_DARKEN_2_TINT);
		shadowColor.alpha = 128;
		rgb_color lightColor = tint_color(base, B_LIGHTEN_2_TINT);
		lightColor.alpha = 128;
		for (int32 i = 0; i < unit; i++) {
			view->SetHighColor(shadowColor);
			view->StrokeLine(BPoint(rect.left, rect.top + i),
				BPoint(rect.right, rect.top + i));
			view->SetHighColor(lightColor);
			view->StrokeLine(BPoint(rect.left, rect.top + unit + i),
				BPoint(rect.right, rect.top + unit + i));
		}
	}

	view->PopState();
}


void
HaikuControlLook::DrawSliderTriangle(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	orientation orientation)
{
	_Outer()->DrawSliderTriangle(view, rect, updateRect, base, base, flags,
		orientation);
}


void
HaikuControlLook::DrawSliderTriangle(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, const rgb_color& fill,
	uint32 flags, orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// figure out frame color
	rgb_color frameLightColor;
	rgb_color frameShadowColor;
	rgb_color shadowColor = (rgb_color){ 0, 0, 0, 60 };

	float topTint = 0.49;
	float middleTint1 = 0.62;
	float middleTint2 = 0.76;
	float bottomTint = 0.90;

	if ((flags & B_DISABLED) != 0) {
		topTint = (topTint + B_NO_TINT) / 2;
		middleTint1 = (middleTint1 + B_NO_TINT) / 2;
		middleTint2 = (middleTint2 + B_NO_TINT) / 2;
		bottomTint = (bottomTint + B_NO_TINT) / 2;
	} else if ((flags & B_HOVER) != 0) {
		topTint *= kHoverTintFactor;
		middleTint1 *= kHoverTintFactor;
		middleTint2 *= kHoverTintFactor;
		bottomTint *= kHoverTintFactor;
	}

	if ((flags & B_FOCUSED) != 0) {
		// focused
		frameLightColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);
		frameShadowColor = frameLightColor;
	} else {
		// figure out the tints to be used
		float frameLightTint;
		float frameShadowTint;

		if ((flags & B_DISABLED) != 0) {
			frameLightTint = 1.30;
			frameShadowTint = 1.35;
			shadowColor.alpha = 30;
		} else {
			frameLightTint = 1.6;
			frameShadowTint = 1.65;
		}

		frameLightColor = tint_color(base, frameLightTint);
		frameShadowColor = tint_color(base, frameShadowTint);
	}

	const float unit = pixel_unit();

	// make room for the shadow
	rect.right -= unit;
	rect.bottom -= unit;

	view->PushState();

	uint32 viewFlags = view->Flags();
	view->SetFlags(viewFlags | B_SUBPIXEL_PRECISE);
	view->SetLineMode(B_ROUND_CAP, B_ROUND_JOIN);
	if (unit > 1)
		view->SetPenSize(unit);

	float centerh = (rect.left + rect.right) / 2;
	float centerv = (rect.top + rect.bottom) / 2;

	// the middle of the outermost line on each side, a pixel wide at 100%
	const float left = rect.left + unit / 2;
	const float top = rect.top + unit / 2;
	const float right = rect.right + 1 - unit / 2;
	const float bottom = rect.bottom + 1 - unit / 2;

	BShape shape;
	if (orientation == B_HORIZONTAL) {
		shape.MoveTo(BPoint(left, bottom));
		shape.LineTo(BPoint(right, bottom));
		shape.LineTo(BPoint(right, bottom - unit));
		shape.LineTo(BPoint(centerh + 0.5, top));
		shape.LineTo(BPoint(left, bottom - unit));
	} else {
		shape.MoveTo(BPoint(right, top));
		shape.LineTo(BPoint(right, bottom));
		shape.LineTo(BPoint(right - unit, bottom));
		shape.LineTo(BPoint(left, centerv + 0.5));
		shape.LineTo(BPoint(right - unit, top));
	}
	shape.Close();

	view->MovePenTo(BPoint(unit, unit));

	view->SetDrawingMode(B_OP_ALPHA);
	view->SetHighColor(shadowColor);
	view->StrokeShape(&shape);

	view->MovePenTo(B_ORIGIN);

	view->SetDrawingMode(B_OP_COPY);
	view->SetHighColor(frameLightColor);
	view->StrokeShape(&shape);

	rect.InsetBy(unit, unit);
	shape.Clear();
	if (orientation == B_HORIZONTAL) {
		shape.MoveTo(BPoint(rect.left, rect.bottom + 1));
		shape.LineTo(BPoint(rect.right + 1, rect.bottom + 1));
		shape.LineTo(BPoint(centerh + 0.5, rect.top));
	} else {
		shape.MoveTo(BPoint(rect.right + 1, rect.top));
		shape.LineTo(BPoint(rect.right + 1, rect.bottom + 1));
		shape.LineTo(BPoint(rect.left, centerv + 0.5));
	}
	shape.Close();

	BGradientLinear gradient;
	if ((flags & B_DISABLED) != 0) {
		_MakeGradient(gradient, rect, fill, topTint, bottomTint);
	} else {
		_MakeGlossyGradient(gradient, rect, fill, topTint, middleTint1,
			middleTint2, bottomTint);
	}

	view->FillShape(&shape, gradient);

	view->SetFlags(viewFlags);
	view->PopState();
}


void
HaikuControlLook::DrawSliderHashMarks(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, int32 count,
	hash_mark_location location, uint32 flags, orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color lightColor;
	rgb_color darkColor;

	if ((flags & B_DISABLED) != 0) {
		lightColor = tint_color(base, 0.9);
		darkColor = tint_color(base, 1.07);
	} else {
		lightColor = tint_color(base, 0.8);
		darkColor = tint_color(base, 1.14);
	}

	int32 hashMarkCount = std::max(count, (int32)2);
		// draw at least two hashmarks at min/max if
		// fHashMarks != B_HASH_MARKS_NONE

	// each mark is a dark and a light line, a pixel wide and 5 pixels long
	// at 100%
	const int32 unit = pixel_unit();
	const float length = 5 * unit - 1;

	float factor;
	float startPos;
	if (orientation == B_HORIZONTAL) {
		factor = (rect.Width() + 1 - 3 * unit) / (hashMarkCount - 1);
		startPos = rect.left + unit;
	} else {
		factor = (rect.Height() + 1 - 3 * unit) / (hashMarkCount - 1);
		startPos = rect.top + unit;
	}

	if (location & B_HASH_MARKS_TOP) {
		view->BeginLineArray(hashMarkCount * 2 * unit);

		float pos = startPos;
		for (int32 i = 0; i < hashMarkCount; i++) {
			for (int32 j = 0; j < unit; j++) {
				float dark = pos + j;
				float light = pos + unit + j;
				if (orientation == B_HORIZONTAL) {
					view->AddLine(BPoint(dark, rect.top),
						BPoint(dark, rect.top + length), darkColor);
					view->AddLine(BPoint(light, rect.top),
						BPoint(light, rect.top + length), lightColor);
				} else {
					view->AddLine(BPoint(rect.left, dark),
						BPoint(rect.left + length, dark), darkColor);
					view->AddLine(BPoint(rect.left, light),
						BPoint(rect.left + length, light), lightColor);
				}
			}

			pos += factor;
		}

		view->EndLineArray();
	}

	if ((location & B_HASH_MARKS_BOTTOM) != 0) {
		view->BeginLineArray(hashMarkCount * 2 * unit);

		float pos = startPos;
		for (int32 i = 0; i < hashMarkCount; i++) {
			for (int32 j = 0; j < unit; j++) {
				float dark = pos + j;
				float light = pos + unit + j;
				if (orientation == B_HORIZONTAL) {
					view->AddLine(BPoint(dark, rect.bottom - length),
						BPoint(dark, rect.bottom), darkColor);
					view->AddLine(BPoint(light, rect.bottom - length),
						BPoint(light, rect.bottom), lightColor);
				} else {
					view->AddLine(BPoint(rect.right - length, dark),
						BPoint(rect.right, dark), darkColor);
					view->AddLine(BPoint(rect.right - length, light),
						BPoint(rect.right, light), lightColor);
				}
			}

			pos += factor;
		}

		view->EndLineArray();
	}
}


void
HaikuControlLook::DrawTabFrame(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, border_style borderStyle, uint32 side)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	if (side == BTabView::kTopSide || side == BTabView::kBottomSide) {
		// draw an inactive tab frame behind all tabs
		borders = B_TOP_BORDER | B_BOTTOM_BORDER;
		if (borderStyle != B_NO_BORDER)
			borders |= B_LEFT_BORDER | B_RIGHT_BORDER;

		// DrawInactiveTab draws 2px border
		// draw tab frame wider to align B_PLAIN_BORDER with it
		if (borderStyle == B_PLAIN_BORDER)
			rect.InsetBy(-line_width(0), 0);
	} else if (side == BTabView::kLeftSide || side == BTabView::kRightSide) {
		// draw an inactive tab frame behind all tabs
		borders = B_LEFT_BORDER | B_RIGHT_BORDER;
		if (borderStyle != B_NO_BORDER)
			borders |= B_TOP_BORDER | B_BOTTOM_BORDER;

		// DrawInactiveTab draws 2px border
		// draw tab frame wider to align B_PLAIN_BORDER with it
		if (borderStyle == B_PLAIN_BORDER)
			rect.InsetBy(0, -line_width(0));
	}

	_Outer()->DrawInactiveTab(view, rect, rect, base, 0, borders, side);
}


void
HaikuControlLook::DrawActiveTab(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, uint32 side, int32, int32, int32, int32)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// Snap the rectangle to pixels to avoid rounding errors.
	rect.left = floorf(rect.left);
	rect.right = floorf(rect.right);
	rect.top = floorf(rect.top);
	rect.bottom = floorf(rect.bottom);

	// save the clipping constraints of the view
	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	rgb_color edgeShadowColor;
	rgb_color edgeLightColor;
	rgb_color frameShadowColor;
	rgb_color frameLightColor;
	rgb_color bevelShadowColor;
	rgb_color bevelLightColor;
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);
	const int32 bevelWidth = line_width(2);
	const float inset = scaled(3);
	BGradientLinear fillGradient;
	fillGradient.SetStart(rect.LeftTop() + BPoint(inset, inset));
	fillGradient.SetEnd(rect.LeftBottom() + BPoint(inset, -inset));

	if ((flags & B_DISABLED) != 0) {
		edgeLightColor = base;
		edgeShadowColor = base;
		frameLightColor = tint_color(base, 1.25);
		frameShadowColor = tint_color(base, 1.30);
		bevelLightColor = tint_color(base, 0.8);
		bevelShadowColor = tint_color(base, 1.07);
		fillGradient.AddColor(tint_color(base, 0.85), 0);
		fillGradient.AddColor(base, 255);
	} else {
		edgeLightColor = tint_color(base, 0.80);
		edgeShadowColor = tint_color(base, 1.03);
		frameLightColor = tint_color(base, 1.30);
		frameShadowColor = tint_color(base, 1.30);
		bevelLightColor = tint_color(base, 0.6);
		bevelShadowColor = tint_color(base, 1.07);
		fillGradient.AddColor(tint_color(base, 0.75), 0);
		fillGradient.AddColor(tint_color(base, 1.03), 255);
	}

	const float kRoundCornerRadius = scaled(4.0f);

	// left top corner dimensions
	BRect leftTopCorner(rect);
	leftTopCorner.right = floorf(leftTopCorner.left + kRoundCornerRadius);
	leftTopCorner.bottom = floorf(rect.top + kRoundCornerRadius);

	// right top corner dimensions
	BRect rightTopCorner(rect);
	rightTopCorner.left = floorf(rightTopCorner.right - kRoundCornerRadius);
	rightTopCorner.bottom = floorf(rect.top + kRoundCornerRadius);

	// left bottom corner dimensions
	BRect leftBottomCorner(rect);
	leftBottomCorner.right = floorf(leftBottomCorner.left + kRoundCornerRadius);
	leftBottomCorner.top = floorf(rect.bottom - kRoundCornerRadius);

	// right bottom corner dimensions
	BRect rightBottomCorner(rect);
	rightBottomCorner.left = floorf(rightBottomCorner.right
		- kRoundCornerRadius);
	rightBottomCorner.top = floorf(rect.bottom - kRoundCornerRadius);

	BRect roundCorner[2];

	switch (side) {
		case B_TOP_BORDER:
			roundCorner[0] = leftTopCorner;
			roundCorner[1] = rightTopCorner;

			// draw the left top corner
			draw_round_corner_frame_left_top(view, leftTopCorner, updateRect,
				base, edgeShadowColor, frameLightColor, edgeWidth, frameWidth);
			draw_round_corner_background_left_top(view, leftTopCorner,
				updateRect, bevelLightColor, fillGradient, bevelWidth);
			// draw the right top corner
			draw_round_corner_frame_right_top(view, rightTopCorner,
				updateRect, base, edgeShadowColor, edgeLightColor,
				frameLightColor, frameShadowColor, edgeWidth, frameWidth);
			draw_round_corner_background_right_top(view, rightTopCorner,
				updateRect, bevelLightColor, bevelShadowColor, fillGradient,
				bevelWidth);
			break;
		case B_BOTTOM_BORDER:
			roundCorner[0] = leftBottomCorner;
			roundCorner[1] = rightBottomCorner;

			// draw the left bottom corner
			draw_round_corner_frame_left_bottom(view, leftBottomCorner,
				updateRect, base, edgeShadowColor, edgeLightColor,
				frameLightColor, frameShadowColor, edgeWidth, frameWidth);
			draw_round_corner_background_left_bottom(view, leftBottomCorner,
				updateRect, bevelLightColor, bevelShadowColor, fillGradient,
				bevelWidth);
			// draw the right bottom corner
			draw_round_corner_frame_right_bottom(view, rightBottomCorner,
				updateRect, base, edgeLightColor, frameShadowColor, edgeWidth,
				frameWidth);
			draw_round_corner_background_right_bottom(view,
				rightBottomCorner, updateRect, bevelShadowColor, fillGradient,
				bevelWidth);
			break;
		case B_LEFT_BORDER:
			roundCorner[0] = leftTopCorner;
			roundCorner[1] = leftBottomCorner;

			// draw the left top corner
			draw_round_corner_frame_left_top(view, leftTopCorner, updateRect,
				base, edgeShadowColor, frameLightColor, edgeWidth, frameWidth);
			draw_round_corner_background_left_top(view, leftTopCorner,
				updateRect, bevelLightColor, fillGradient, bevelWidth);
			// draw the left bottom corner
			draw_round_corner_frame_left_bottom(view, leftBottomCorner,
				updateRect, base, edgeShadowColor, edgeLightColor,
				frameLightColor, frameShadowColor, edgeWidth, frameWidth);
			draw_round_corner_background_left_bottom(view, leftBottomCorner,
				updateRect, bevelLightColor, bevelShadowColor, fillGradient,
				bevelWidth);
			break;
		case B_RIGHT_BORDER:
			roundCorner[0] = rightTopCorner;
			roundCorner[1] = rightBottomCorner;

			// draw the right top corner
			draw_round_corner_frame_right_top(view, rightTopCorner,
				updateRect, base, edgeShadowColor, edgeLightColor,
				frameLightColor, frameShadowColor, edgeWidth, frameWidth);
			draw_round_corner_background_right_top(view, rightTopCorner,
				updateRect, bevelLightColor, bevelShadowColor, fillGradient,
				bevelWidth);
			// draw the right bottom corner
			draw_round_corner_frame_right_bottom(view, rightBottomCorner,
				updateRect, base, edgeLightColor, frameShadowColor, edgeWidth,
				frameWidth);
			draw_round_corner_background_right_bottom(view,
				rightBottomCorner, updateRect, bevelShadowColor, fillGradient,
				bevelWidth);
			break;
	}

	// clip out the corners
	view->ClipToInverseRect(roundCorner[0]);
	view->ClipToInverseRect(roundCorner[1]);

	uint32 bordersToDraw = 0;
	switch (side) {
		case B_TOP_BORDER:
			bordersToDraw = (B_LEFT_BORDER | B_TOP_BORDER | B_RIGHT_BORDER);
			break;
		case B_BOTTOM_BORDER:
			bordersToDraw = (B_LEFT_BORDER | B_BOTTOM_BORDER | B_RIGHT_BORDER);
			break;
		case B_LEFT_BORDER:
			bordersToDraw = (B_LEFT_BORDER | B_BOTTOM_BORDER | B_TOP_BORDER);
			break;
		case B_RIGHT_BORDER:
			bordersToDraw = (B_RIGHT_BORDER | B_BOTTOM_BORDER | B_TOP_BORDER);
			break;
	}

	// draw the rest of frame and fill
	draw_frame(view, rect, edgeShadowColor, edgeShadowColor, edgeLightColor,
		edgeLightColor, borders, edgeWidth);
	if (side == B_TOP_BORDER || side == B_BOTTOM_BORDER) {
		if ((borders & B_LEFT_BORDER) == 0)
			rect.left += edgeWidth;
		if ((borders & B_RIGHT_BORDER) == 0)
			rect.right -= edgeWidth;
	} else if (side == B_LEFT_BORDER || side == B_RIGHT_BORDER) {
		if ((borders & B_TOP_BORDER) == 0)
			rect.top += edgeWidth;
		if ((borders & B_BOTTOM_BORDER) == 0)
			rect.bottom -= edgeWidth;
	}

	draw_frame(view, rect, frameLightColor, frameLightColor, frameShadowColor,
		frameShadowColor, bordersToDraw, frameWidth);

	draw_frame(view, rect, bevelLightColor, bevelLightColor, bevelShadowColor,
		bevelShadowColor, B_ALL_BORDERS, bevelWidth);

	view->FillRect(rect, fillGradient);

	// restore the clipping constraints of the view
	view->PopState();
}


void
HaikuControlLook::DrawInactiveTab(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, uint32 side, int32, int32, int32, int32)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color edgeShadowColor;
	rgb_color edgeLightColor;
	rgb_color frameShadowColor;
	rgb_color frameLightColor;
	rgb_color bevelShadowColor;
	rgb_color bevelLightColor;
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);
	const int32 bevelWidth = line_width(2);
	const float inset = scaled(3);
	BGradientLinear fillGradient;
	fillGradient.SetStart(rect.LeftTop() + BPoint(inset, inset));
	fillGradient.SetEnd(rect.LeftBottom() + BPoint(inset, -inset));

	if ((flags & B_DISABLED) != 0) {
		edgeLightColor = base;
		edgeShadowColor = base;
		frameLightColor = tint_color(base, 1.25);
		frameShadowColor = tint_color(base, 1.30);
		bevelLightColor = tint_color(base, 0.8);
		bevelShadowColor = tint_color(base, 1.07);
		fillGradient.AddColor(tint_color(base, 0.85), 0);
		fillGradient.AddColor(base, 255);
	} else {
		if (base.IsLight()) {
			edgeLightColor = tint_color(base, 0.80);
			edgeShadowColor = tint_color(base, 1.03);
			frameLightColor = tint_color(base, 1.30);
			frameShadowColor = tint_color(base, 1.30);
			bevelLightColor = tint_color(base, 1.10);
			bevelShadowColor = tint_color(base, 1.17);
			fillGradient.AddColor(tint_color(base, 1.12), 0);
			fillGradient.AddColor(tint_color(base, 1.08), 255);
		} else {
			edgeLightColor = tint_color(base, 1.20);
			edgeShadowColor = tint_color(base, 0.95);
			frameLightColor = tint_color(base, 1.08);
			frameShadowColor = tint_color(base, 0.94);
			bevelLightColor = tint_color(base, 1.04);
			bevelShadowColor = tint_color(base, 0.92);
			fillGradient.AddColor(tint_color(base, 0.89), 0);
			fillGradient.AddColor(tint_color(base, 0.85), 255);
		}
	}
	BRect background = rect;
	bool isVertical;
	switch (side) {
		default:
		case BTabView::kTopSide:
			rect.top += scaled(4);
			background.bottom = rect.top;
			isVertical = false;
			break;

		case BTabView::kBottomSide:
			rect.bottom -= scaled(4);
			background.top = rect.bottom;
			isVertical = false;
			break;

		case BTabView::kLeftSide:
			rect.left += scaled(4);
			background.right = rect.left;
			isVertical = true;
			break;

		case BTabView::kRightSide:
			rect.right -= scaled(4);
			background.left = rect.right;
			isVertical = true;
			break;
	}

	// active tabs stand out at the top, but this is an inactive tab
	view->SetHighColor(base);
	view->FillRect(background);

	// frame and fill
	// Note that _DrawFrame also insets the rect, so each of the calls here
	// operate on a smaller rect than the previous ones
	draw_frame(view, rect, edgeShadowColor, edgeShadowColor, edgeLightColor,
		edgeLightColor, borders, edgeWidth);

	draw_frame(view, rect, frameLightColor, frameLightColor, frameShadowColor,
		frameShadowColor, borders, frameWidth);

	if (rect.IsValid()) {
		if (isVertical) {
			draw_frame(view, rect, bevelShadowColor, bevelShadowColor,
				bevelLightColor, bevelLightColor, B_TOP_BORDER & ~borders,
				bevelWidth);
		} else {
			draw_frame(view, rect, bevelShadowColor, bevelShadowColor,
				bevelLightColor, bevelLightColor, B_LEFT_BORDER & ~borders,
				bevelWidth);
		}
	} else {
		if (isVertical) {
			if ((B_LEFT_BORDER & ~borders) != 0)
				rect.left += bevelWidth;
		} else {
			if ((B_TOP_BORDER & ~borders) != 0)
				rect.top += bevelWidth;
		}
	}

	view->FillRect(rect, fillGradient);
}


void
HaikuControlLook::DrawSplitter(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, orientation orientation, uint32 flags,
	uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color background;
	if ((flags & (B_CLICKED | B_ACTIVATED)) != 0)
		background = tint_color(base, B_DARKEN_1_TINT);
	else
		background = base;

	rgb_color light = tint_color(background, 0.6);
	rgb_color shadow = tint_color(background, 1.21);

	// frame
	if (borders != 0 && rect.Width() > 3 && rect.Height() > 3)
		_Outer()->DrawRaisedBorder(view, rect, updateRect, background, flags,
			borders);

	// dots and rest of background
	if (orientation == B_HORIZONTAL) {
		if (rect.Width() > 2) {
			// background on left/right
			BRegion region(rect);
			rect.left = floorf((rect.left + rect.right) / 2.0 - 0.5);
			rect.right = rect.left + 1;
			region.Exclude(rect);
			view->SetHighColor(background);
			view->FillRegion(&region);
		}

		BPoint dot = rect.LeftTop();
		BPoint stop = rect.LeftBottom();
		int32 num = 1;
		while (dot.y <= stop.y) {
			rgb_color col1;
			rgb_color col2;
			switch (num) {
				case 1:
					col1 = background;
					col2 = background;
					break;
				case 2:
					col1 = shadow;
					col2 = background;
					break;
				case 3:
				default:
					col1 = background;
					col2 = light;
					num = 0;
					break;
			}
			view->SetHighColor(col1);
			view->StrokeLine(dot, dot, B_SOLID_HIGH);
			view->SetHighColor(col2);
			dot.x++;
			view->StrokeLine(dot, dot, B_SOLID_HIGH);
			dot.x -= 1.0;
			// next pixel
			num++;
			dot.y++;
		}
	} else {
		if (rect.Height() > 2) {
			// background on left/right
			BRegion region(rect);
			rect.top = floorf((rect.top + rect.bottom) / 2.0 - 0.5);
			rect.bottom = rect.top + 1;
			region.Exclude(rect);
			view->SetHighColor(background);
			view->FillRegion(&region);
		}

		BPoint dot = rect.LeftTop();
		BPoint stop = rect.RightTop();
		int32 num = 1;
		while (dot.x <= stop.x) {
			rgb_color col1;
			rgb_color col2;
			switch (num) {
				case 1:
					col1 = background;
					col2 = background;
					break;
				case 2:
					col1 = shadow;
					col2 = background;
					break;
				case 3:
				default:
					col1 = background;
					col2 = light;
					num = 0;
					break;
			}
			view->SetHighColor(col1);
			view->StrokeLine(dot, dot, B_SOLID_HIGH);
			view->SetHighColor(col2);
			dot.y++;
			view->StrokeLine(dot, dot, B_SOLID_HIGH);
			dot.y -= 1.0;
			// next pixel
			num++;
			dot.x++;
		}
	}
}


// #pragma mark -


/*!	How many pixels wide the line \a index pixels in from the edge of a
	frame of \a lines lines around \a rect is drawn: as line_width() has it,
	so that a frame is as thick as the room BBox and BTabView leave for it.
	Not more than \a rect has room for, as for a box used as separator.
*/
static int32
frame_line_width(const BRect& rect, int32 lines, uint32 borders, int32 index)
{
	int32 width = line_width(index);
	if (width == 1)
		return 1;

	const int32 horizontal = ((borders & BControlLook::B_TOP_BORDER) != 0)
		+ ((borders & BControlLook::B_BOTTOM_BORDER) != 0);
	const int32 vertical = ((borders & BControlLook::B_LEFT_BORDER) != 0)
		+ ((borders & BControlLook::B_RIGHT_BORDER) != 0);
	if (horizontal > 0)
		width = std::min(width,
			(rect.IntegerHeight() + 1) / (horizontal * lines));
	if (vertical > 0)
		width = std::min(width, (rect.IntegerWidth() + 1) / (vertical * lines));

	return std::max((int32)1, width);
}


void
HaikuControlLook::DrawBorder(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, border_style borderStyle, uint32 flags,
	uint32 borders)
{
	if (borderStyle == B_NO_BORDER)
		return;

	rgb_color scrollbarFrameColor = tint_color(base, B_DARKEN_2_TINT);
	if (base.red + base.green + base.blue <= 128 * 3) {
		scrollbarFrameColor = tint_color(base, B_LIGHTEN_1_TINT);
	}

	if ((flags & B_FOCUSED) != 0)
		scrollbarFrameColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);

	// a plain border is the frame line of a fancy one
	const int32 lines = borderStyle == B_FANCY_BORDER ? 2 : 1;

	if (borderStyle == B_FANCY_BORDER) {
		const int32 width = frame_line_width(rect, lines, borders, 0);
		for (int32 i = 0; i < width; i++)
			_DrawOuterResessedFrame(view, rect, base, flags, borders);
	}

	const int32 width = frame_line_width(rect, lines, borders, 1);
	for (int32 i = 0; i < width; i++) {
		_DrawFrame(view, rect, scrollbarFrameColor, scrollbarFrameColor,
			scrollbarFrameColor, scrollbarFrameColor, borders);
	}
}


void
HaikuControlLook::DrawRaisedBorder(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	rgb_color lightColor;
	rgb_color shadowColor;

	if ((flags & B_DISABLED) != 0) {
		lightColor = base;
		shadowColor = base;
	} else {
		lightColor = tint_color(base, 0.85);
		shadowColor = tint_color(base, 1.07);
	}

	_DrawFrame(view, rect, lightColor, lightColor, shadowColor, shadowColor,
		borders);
}


void
HaikuControlLook::DrawTextControlBorder(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	rgb_color dark1BorderColor;
	rgb_color dark2BorderColor;
	rgb_color navigationColor = ui_color(B_KEYBOARD_NAVIGATION_COLOR);
	rgb_color invalidColor = ui_color(B_FAILURE_COLOR);
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);

	if ((flags & B_DISABLED) != 0) {
		draw_outer_recessed_frame(view, rect, _EdgeColor(base, true, flags),
			_EdgeColor(base, false, flags), flags, borders, edgeWidth);

		if ((flags & B_BLEND_FRAME) != 0)
			dark1BorderColor = (rgb_color){ 0, 0, 0, 40 };
		else
			dark1BorderColor = tint_color(base, 1.15);
		dark2BorderColor = dark1BorderColor;
	} else if ((flags & B_CLICKED) != 0) {
		dark1BorderColor = tint_color(base, 1.50);
		dark2BorderColor = tint_color(base, 1.49);

		// BCheckBox uses this to indicate the clicked state...
		draw_frame(view, rect,
			dark1BorderColor, dark1BorderColor,
			dark2BorderColor, dark2BorderColor, B_ALL_BORDERS, edgeWidth);

		dark2BorderColor = dark1BorderColor;
	} else {
		draw_outer_recessed_frame(view, rect, _EdgeColor(base, true, flags),
			_EdgeColor(base, false, flags), flags, borders, edgeWidth);

		if ((flags & B_BLEND_FRAME) != 0) {
			dark1BorderColor = (rgb_color){ 0, 0, 0, 102 };
			dark2BorderColor = (rgb_color){ 0, 0, 0, 97 };
		} else {
			dark1BorderColor = tint_color(base, 1.40);
			dark2BorderColor = tint_color(base, 1.38);
		}
	}

	if ((flags & B_DISABLED) == 0 && (flags & B_FOCUSED) != 0) {
		dark1BorderColor = navigationColor;
		dark2BorderColor = navigationColor;
	}

	if ((flags & B_DISABLED) == 0 && (flags & B_INVALID) != 0) {
		dark1BorderColor = invalidColor;
		dark2BorderColor = invalidColor;
	}

	if ((flags & B_BLEND_FRAME) != 0) {
		drawing_mode oldMode = view->DrawingMode();
		view->SetDrawingMode(B_OP_ALPHA);

		draw_frame(view, rect,
			dark1BorderColor, dark1BorderColor,
			dark2BorderColor, dark2BorderColor, borders, frameWidth);

		view->SetDrawingMode(oldMode);
	} else {
		draw_frame(view, rect,
			dark1BorderColor, dark1BorderColor,
			dark2BorderColor, dark2BorderColor, borders, frameWidth);
	}
}


void
HaikuControlLook::DrawGroupFrame(BView* view, BRect& rect, const BRect& updateRect,
	const rgb_color& base, uint32 borders)
{
	rgb_color frameColor = tint_color(base, 1.30);
	rgb_color bevelLight = tint_color(base, 0.8);
	rgb_color bevelShadow = tint_color(base, 1.03);

	const int32 edgeWidth = frame_line_width(rect, 3, borders, 0);
	const int32 frameWidth = frame_line_width(rect, 3, borders, 1);
	const int32 bevelWidth = frame_line_width(rect, 3, borders, 2);

	for (int32 i = 0; i < edgeWidth; i++) {
		_DrawFrame(view, rect, bevelShadow, bevelShadow, bevelLight,
			bevelLight, borders);
	}

	for (int32 i = 0; i < frameWidth; i++) {
		_DrawFrame(view, rect, frameColor, frameColor, frameColor, frameColor,
			borders);
	}

	for (int32 i = 0; i < bevelWidth; i++) {
		_DrawFrame(view, rect, bevelLight, bevelLight, bevelShadow,
			bevelShadow, borders);
	}
}


void
HaikuControlLook::DrawLabel(BView* view, const char* label, BRect rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	const rgb_color* textColor)
{
	_Outer()->DrawLabel(view, label, NULL, rect, updateRect, base, flags,
		_Outer()->DefaultLabelAlignment(), textColor);
}


void
HaikuControlLook::DrawLabel(BView* view, const char* label, BRect rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	const BAlignment& alignment, const rgb_color* textColor)
{
	_Outer()->DrawLabel(view, label, NULL, rect, updateRect, base, flags,
		alignment, textColor);
}


void
HaikuControlLook::DrawLabel(BView* view, const char* label, const rgb_color& base,
	uint32 flags, const BPoint& where, const rgb_color* textColor)
{
	// setup the text color

	BWindow* window = view->Window();
	bool isDesktop = window != NULL && window->Feel() == kDesktopWindowFeel
		&& window->Look() == kDesktopWindowLook && view->Parent() != NULL
		&& view->Parent()->Parent() == NULL && (flags & B_IGNORE_OUTLINE) == 0;

	rgb_color low;
	rgb_color color;
	rgb_color glowColor;

	if (textColor != NULL)
		glowColor = *textColor;
	else {
		glowColor = ui_color((flags & B_IS_CONTROL) != 0
			? B_CONTROL_TEXT_COLOR : B_PANEL_TEXT_COLOR);

		// A parent that only set its background still has a black high color,
		// which can't be read on a dark one, so it isn't used then.
		if (view->Parent() != NULL) {
			const rgb_color parentColor = view->Parent()->HighColor();
			if (abs(parentColor.Brightness() - base.Brightness())
					>= kMinLabelContrast) {
				glowColor = parentColor;
			}
		}
	}

	color = glowColor;

	if (isDesktop)
		low = view->Parent()->ViewColor();
	else
		low = base;

	view->PushState();

	if (isDesktop) {
		// enforce proper use of desktop label colors
		if (low.Brightness() <= ui_color(B_DESKTOP_COLOR).Brightness()) {
			color = kWhite;
			glowColor = kBlack;
		} else {
			color = kBlack;
			glowColor = kWhite;
		}

		// drawing occurs on the desktop
		if (_Outer()->fCachedWorkspace != current_workspace()) {
			int8 indice = 0;
			int32 mask;
			bool tmpOutline;
			while (_Outer()->fBackgroundInfo.FindInt32("be:bgndimginfoworkspaces",
					indice, &mask) == B_OK
				&& _Outer()->fBackgroundInfo.FindBool("be:bgndimginfoerasetext",
					indice, &tmpOutline) == B_OK) {

				if (((1 << current_workspace()) & mask) != 0) {
					fCachedOutline = tmpOutline;
					_Outer()->fCachedWorkspace = current_workspace();
					break;
				}
				indice++;
			}
		}

		if (fCachedOutline) {
			BFont font;
			view->GetFont(&font);

			view->SetDrawingMode(B_OP_ALPHA);
			view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);

			// Draw glow or outline
			if (glowColor.IsLight()) {
				font.SetFalseBoldWidth(2.0);
				view->SetFont(&font, B_FONT_FALSE_BOLD_WIDTH);

				glowColor.alpha = 30;
				view->SetHighColor(glowColor);
				view->DrawString(label, where);

				font.SetFalseBoldWidth(1.0);
				view->SetFont(&font, B_FONT_FALSE_BOLD_WIDTH);

				glowColor.alpha = 65;
				view->SetHighColor(glowColor);
				view->DrawString(label, where);

				font.SetFalseBoldWidth(0.0);
				view->SetFont(&font, B_FONT_FALSE_BOLD_WIDTH);
			} else {
				font.SetFalseBoldWidth(1.0);
				view->SetFont(&font, B_FONT_FALSE_BOLD_WIDTH);

				glowColor.alpha = 30;
				view->SetHighColor(glowColor);
				view->DrawString(label, where);

				font.SetFalseBoldWidth(0.0);
				view->SetFont(&font, B_FONT_FALSE_BOLD_WIDTH);

				glowColor.alpha = 200;
				view->SetHighColor(glowColor);
				view->DrawString(label, BPoint(where.x + 1, where.y + 1));
			}
		}
	}

	if ((flags & B_DISABLED) != 0)
		color = disable_color(color, low);

	view->SetHighColor(color);
	view->SetDrawingMode(B_OP_OVER);
	view->DrawString(label, where);
	view->PopState();
}


/*!	Whether BFont::TruncateString() with B_TRUNCATE_END would change \a string,
	decided as it does, with one server round trip instead of its two.
*/
static bool
needs_end_truncation(const BFont& font, const BString& string, float width)
{
	int32 charCount = string.CountChars();
	if (charCount == 0)
		return false;

	float* escapements = new(std::nothrow) float[charCount];
	if (escapements == NULL)
		return true;

	font.GetEscapements(string.String(), charCount, NULL, escapements);

	// as truncate_string() measures it
	width += 1.f / 128;
	const float fontSize = font.Size();
	float totalWidth = 0;
	bool truncate = false;
	for (int32 i = 0; i < charCount; i++) {
		float charWidth = escapements[i] * fontSize;
		if (totalWidth + charWidth > width) {
			truncate = true;
			break;
		}
		totalWidth += charWidth;
	}

	delete[] escapements;
	return truncate;
}


void
HaikuControlLook::DrawLabel(BView* view, const char* label, const BBitmap* icon,
	BRect rect, const BRect& updateRect, const rgb_color& base, uint32 flags,
	const BAlignment& alignment, const rgb_color* textColor)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	if (label == NULL && icon == NULL)
		return;

	if (label == NULL) {
		// icon only
		BRect alignedRect = BLayoutUtils::AlignInFrame(rect,
			icon->Bounds().Size(), alignment);
		drawing_mode oldMode = view->DrawingMode();
		view->SetDrawingMode(B_OP_OVER);
		view->DrawBitmap(icon, alignedRect.LeftTop());
		view->SetDrawingMode(oldMode);
		return;
	}

	// label, possibly with icon
	float availableWidth = rect.Width() + 1;
	float width = 0;
	float textOffset = 0;
	float height = 0;

	if (icon != NULL) {
		width = icon->Bounds().Width() + _Outer()->DefaultLabelSpacing() + 1;
		height = icon->Bounds().Height() + 1;
		textOffset = width;
		availableWidth -= textOffset;
	}

	// truncate the label if necessary and get the width and height
	BString truncatedLabel(label);

	BFont font;
	view->GetFont(&font);

	if (needs_end_truncation(font, truncatedLabel, availableWidth))
		font.TruncateString(&truncatedLabel, B_TRUNCATE_END, availableWidth);
	width += ceilf(font.StringWidth(truncatedLabel.String()));

	font_height fontHeight;
	font.GetHeight(&fontHeight);
	float textHeight = ceilf(fontHeight.ascent) + ceilf(fontHeight.descent);
	height = std::max(height, textHeight);

	// handle alignment
	BRect alignedRect(BLayoutUtils::AlignOnRect(rect,
		BSize(width - 1, height - 1), alignment));

	if (icon != NULL) {
		BPoint location(alignedRect.LeftTop());
		if (icon->Bounds().Height() + 1 < height)
			location.y += ceilf((height - icon->Bounds().Height() - 1) / 2);

		drawing_mode oldMode = view->DrawingMode();
		view->SetDrawingMode(B_OP_OVER);
		view->DrawBitmap(icon, location);
		view->SetDrawingMode(oldMode);
	}

	BPoint location(alignedRect.left + textOffset,
		alignedRect.top + ceilf(fontHeight.ascent));
	if (textHeight < height)
		location.y += ceilf((height - textHeight) / 2);

	_Outer()->DrawLabel(view, truncatedLabel.String(), base, flags, location,
		textColor);
}


void
HaikuControlLook::GetFrameInsets(frame_type frameType, uint32 flags, float& _left,
	float& _top, float& _right, float& _bottom)
{
	// All frames have the same inset on each side.
	float inset = 0;

	switch (frameType) {
		case B_BUTTON_FRAME:
			inset = 2;
			break;
		case B_GROUP_FRAME:
		case B_MENU_FIELD_FRAME:
			inset = 3;
			break;
		case B_SCROLL_VIEW_FRAME:
		case B_TEXT_CONTROL_FRAME:
			inset = 2;
			break;
	}

	inset = ceilf(inset * ui_scale());

	if (frameType == B_BUTTON_FRAME && (flags & B_DEFAULT_BUTTON) != 0) {
		// 3 more at 100%, scaled as BButton::MakeDefault() grows a button
		// without a layout, so that both are as large at any scale
		inset += std::max(1.0f, roundf(3 * ui_scale()));
	}

	_left = inset;
	_top = inset;
	_right = inset;
	_bottom = inset;
}


void
HaikuControlLook::GetBackgroundInsets(background_type backgroundType,
	uint32 flags, float& _left, float& _top, float& _right, float& _bottom)
{
	// Most backgrounds have the same inset on each side.
	float inset = 0;

	switch (backgroundType) {
		case B_BUTTON_BACKGROUND:
		case B_MENU_BACKGROUND:
		case B_MENU_BAR_BACKGROUND:
		case B_MENU_FIELD_BACKGROUND:
		case B_MENU_ITEM_BACKGROUND:
			inset = 1;
			break;
		case B_BUTTON_WITH_POP_UP_BACKGROUND:
			_left = 1;
			_top = 1;
			_right = 1 + ComposeSpacing(kButtonPopUpIndicatorWidth);
			_bottom = 1;
			return;
		case B_HORIZONTAL_SCROLL_BAR_BACKGROUND:
			_left = 2;
			_top = 0;
			_right = 1;
			_bottom = 0;
			return;
		case B_VERTICAL_SCROLL_BAR_BACKGROUND:
			_left = 0;
			_top = 2;
			_right = 0;
			_bottom = 1;
			return;
	}

	_left = inset;
	_top = inset;
	_right = inset;
	_bottom = inset;
}


void
HaikuControlLook::DrawButtonWithPopUpBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, uint32 flags,
	uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, 0.0f, 0.0f, 0.0f, 0.0f,
		base, true, flags, borders, orientation);
}


void
HaikuControlLook::DrawButtonWithPopUpBackground(BView* view, BRect& rect,
	const BRect& updateRect, float radius, const rgb_color& base, uint32 flags,
	uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, radius, radius, radius,
		radius, base, true, flags, borders, orientation);
}


void
HaikuControlLook::DrawButtonWithPopUpBackground(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	uint32 flags, uint32 borders, orientation orientation)
{
	_DrawButtonBackground(view, rect, updateRect, leftTopRadius,
		rightTopRadius, leftBottomRadius, rightBottomRadius, base, true, flags,
		borders, orientation);
}


// #pragma mark -


void
HaikuControlLook::_DrawButtonFrame(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	const rgb_color& background, uint32 flags, uint32 borders)
{
	if (!rect.IsValid())
		return;

	// radii are given at 100%
	leftTopRadius = scaled(leftTopRadius);
	rightTopRadius = scaled(rightTopRadius);
	leftBottomRadius = scaled(leftBottomRadius);
	rightBottomRadius = scaled(rightBottomRadius);
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = line_width(1);

	// save the clipping constraints of the view
	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	// If the button is flat and neither activated nor otherwise highlighted
	// (mouse hovering or focussed), draw it flat.
	if ((flags & B_FLAT) != 0
		&& (flags & (B_ACTIVATED | B_PARTIALLY_ACTIVATED)) == 0
		&& ((flags & (B_HOVER | B_FOCUSED)) == 0
			|| (flags & B_DISABLED) != 0)) {
		draw_frame(view, rect, background, background, background,
			background, borders, edgeWidth);
		draw_frame(view, rect, background, background, background,
			background, borders, frameWidth);
		view->PopState();
		return;
	}

	// outer edge colors
	rgb_color edgeLightColor;
	rgb_color edgeShadowColor;

	// default button frame color
	rgb_color defaultIndicatorColor = ui_color(B_CONTROL_BORDER_COLOR);
	rgb_color cornerBgColor;

	if ((flags & B_DISABLED) != 0) {
		defaultIndicatorColor = disable_color(defaultIndicatorColor,
			background);
	}

	drawing_mode oldMode = view->DrawingMode();

	if ((flags & B_DEFAULT_BUTTON) != 0) {
		cornerBgColor = defaultIndicatorColor;
		edgeLightColor = _EdgeColor(defaultIndicatorColor, false, flags);
		edgeShadowColor = _EdgeColor(defaultIndicatorColor, true, flags);

		// draw default button indicator
		// Allow a 1-pixel border of the background to come through. Both
		// follow the scale, as the frame insets do.
		float scale = ui_scale();
		float gap = std::max(1.0f, roundf(scale));
		int32 width = (int32)(std::max(1.0f, roundf(3 * scale)) - gap);
		rect.InsetBy(gap, gap);

		view->SetHighColor(defaultIndicatorColor);
		for (int32 i = 0; i < width; i++) {
			view->StrokeRoundRect(rect, leftTopRadius, leftTopRadius);
			rect.InsetBy(1, 1);
		}
	} else {
		cornerBgColor = background;
		if ((flags & B_BLEND_FRAME) != 0) {
			// set the background color to transparent for the case
			// that we are on the desktop
			cornerBgColor.alpha = 0;
			view->SetDrawingMode(B_OP_ALPHA);
		}

		edgeLightColor = _EdgeColor(background, false, flags);
		edgeShadowColor = _EdgeColor(background, true, flags);
	}

	// frame colors
	rgb_color frameLightColor  = _FrameLightColor(base, flags);
	rgb_color frameShadowColor = _FrameShadowColor(base, flags);

	// rounded corners

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_TOP_BORDER) != 0
		&& leftTopRadius > 0) {
		// draw left top rounded corner
		BRect leftTopCorner(floorf(rect.left), floorf(rect.top),
			floorf(rect.left + leftTopRadius),
			floorf(rect.top + leftTopRadius));
		BRect cornerRect(leftTopCorner);
		draw_round_corner_frame_left_top(view, leftTopCorner, updateRect,
			cornerBgColor, edgeShadowColor, frameLightColor, edgeWidth,
			frameWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_TOP_BORDER) != 0 && (borders & B_RIGHT_BORDER) != 0
		&& rightTopRadius > 0) {
		// draw right top rounded corner
		BRect rightTopCorner(floorf(rect.right - rightTopRadius),
			floorf(rect.top), floorf(rect.right),
			floorf(rect.top + rightTopRadius));
		BRect cornerRect(rightTopCorner);
		draw_round_corner_frame_right_top(view, rightTopCorner, updateRect,
			cornerBgColor, edgeShadowColor, edgeLightColor,
			frameLightColor, frameShadowColor, edgeWidth, frameWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& leftBottomRadius > 0) {
		// draw left bottom rounded corner
		BRect leftBottomCorner(floorf(rect.left),
			floorf(rect.bottom - leftBottomRadius),
			floorf(rect.left + leftBottomRadius), floorf(rect.bottom));
		BRect cornerRect(leftBottomCorner);
		draw_round_corner_frame_left_bottom(view, leftBottomCorner,
			updateRect, cornerBgColor, edgeShadowColor, edgeLightColor,
			frameLightColor, frameShadowColor, edgeWidth, frameWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_RIGHT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& rightBottomRadius > 0) {
		// draw right bottom rounded corner
		BRect rightBottomCorner(floorf(rect.right - rightBottomRadius),
			floorf(rect.bottom - rightBottomRadius), floorf(rect.right),
			floorf(rect.bottom));
		BRect cornerRect(rightBottomCorner);
		draw_round_corner_frame_right_bottom(view, rightBottomCorner,
			updateRect, cornerBgColor, edgeLightColor, frameShadowColor,
			edgeWidth, frameWidth);
		view->ClipToInverseRect(cornerRect);
	}

	// draw outer edge
	rgb_color edgeBase = (flags & B_DEFAULT_BUTTON) != 0
		? defaultIndicatorColor : background;
	draw_outer_recessed_frame(view, rect, _EdgeColor(edgeBase, true, flags),
		_EdgeColor(edgeBase, false, flags), flags, borders, edgeWidth);

	view->SetDrawingMode(oldMode);

	// draw frame
	if ((flags & B_BLEND_FRAME) != 0) {
		drawing_mode oldDrawingMode = view->DrawingMode();
		view->SetDrawingMode(B_OP_ALPHA);

		draw_frame(view, rect, frameLightColor, frameLightColor,
			frameShadowColor, frameShadowColor, borders, frameWidth);

		view->SetDrawingMode(oldDrawingMode);
	} else {
		draw_frame(view, rect, frameLightColor, frameLightColor,
			frameShadowColor, frameShadowColor, borders, frameWidth);
	}

	// restore the clipping constraints of the view
	view->PopState();
}


void
HaikuControlLook::_DrawOuterResessedFrame(BView* view, BRect& rect,
	const rgb_color& base, uint32 flags, uint32 borders)
{
	draw_outer_recessed_frame(view, rect, _EdgeColor(base, true, flags),
		_EdgeColor(base, false, flags), flags, borders, 1);
}


void
HaikuControlLook::_DrawFrame(BView* view, BRect& rect, const rgb_color& left,
	const rgb_color& top, const rgb_color& right, const rgb_color& bottom,
	uint32 borders)
{
	draw_frame(view, rect, left, top, right, bottom, borders, 1);
}


void
HaikuControlLook::_DrawFrame(BView* view, BRect& rect, const rgb_color& left,
	const rgb_color& top, const rgb_color& right, const rgb_color& bottom,
	const rgb_color& rightTop, const rgb_color& leftBottom, uint32 borders)
{
	draw_frame(view, rect, left, top, right, bottom, rightTop, leftBottom,
		borders, 1);
}


void
HaikuControlLook::_DrawButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	bool popupIndicator, uint32 flags, uint32 borders, orientation orientation)
{
	if (!rect.IsValid())
		return;

	// radii are given at 100%
	leftTopRadius = scaled(leftTopRadius);
	rightTopRadius = scaled(rightTopRadius);
	leftBottomRadius = scaled(leftBottomRadius);
	rightBottomRadius = scaled(rightBottomRadius);

	// save the clipping constraints of the view
	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	// If the button is flat and neither activated nor otherwise highlighted
	// (mouse hovering or focussed), draw it flat.
	if ((flags & B_FLAT) != 0
		&& (flags & (B_ACTIVATED | B_PARTIALLY_ACTIVATED)) == 0
		&& ((flags & (B_HOVER | B_FOCUSED)) == 0
			|| (flags & B_DISABLED) != 0)) {
		rgb_color flatBase = base;
		if (view->Parent() != NULL)
			flatBase = view->Parent()->LowColor();
		_DrawFlatButtonBackground(view, rect, updateRect, flatBase, popupIndicator,
			flags, borders, orientation);
	} else {
		BRegion clipping(rect);
		_DrawNonFlatButtonBackground(view, rect, updateRect, clipping,
			leftTopRadius, rightTopRadius, leftBottomRadius, rightBottomRadius,
			base, popupIndicator, flags, borders, orientation);
	}

	// restore the clipping constraints of the view
	view->PopState();
}


void
HaikuControlLook::_DrawFlatButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, const rgb_color& base, bool popupIndicator,
	uint32 flags, uint32 borders, orientation orientation)
{
	draw_frame(view, rect, base, base, base, base, borders, line_width(2));
		// Not an actual frame, but the method insets our rect as needed.

	view->SetHighColor(base);
	view->FillRect(rect);

	if (popupIndicator) {
		BRect indicatorRect(rect);
		rect.right -= ComposeSpacing(kButtonPopUpIndicatorWidth);
		indicatorRect.left = rect.right + 1 + 2 * pixel_unit();
			// 2 pixels for the separator at 100%

		view->SetHighColor(base);
		view->FillRect(indicatorRect);

		_DrawPopUpMarker(view, indicatorRect, base, flags);
	}
}


void
HaikuControlLook::_DrawNonFlatButtonBackground(BView* view, BRect& rect,
	const BRect& updateRect, BRegion& clipping, float leftTopRadius,
	float rightTopRadius, float leftBottomRadius, float rightBottomRadius,
	const rgb_color& base, bool popupIndicator, uint32 flags, uint32 borders,
	orientation orientation)
{
	// inner bevel colors
	rgb_color bevelLightColor  = _BevelLightColor(base, flags);
	rgb_color bevelShadowColor = _BevelShadowColor(base, flags);

	// button corners color
	rgb_color buttonCornerColor;
	if ((flags & B_DISABLED) != 0)
		buttonCornerColor = tint_color(base, 0.84 /* lighten "< 1" */);
	else
		buttonCornerColor = tint_color(base, 0.7 /* lighten "< 1" */);

	// the frame's edge and line are around the background, then the bevel
	const int32 frameWidth = line_width(0) + line_width(1);
	const int32 bevelWidth = line_width(2);
	const int32 unit = pixel_unit();

	// surface top gradient
	BGradientLinear fillGradient;
	_MakeButtonGradient(fillGradient, rect, base, flags, orientation);

	// rounded corners

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_TOP_BORDER) != 0
		&& leftTopRadius > 0) {
		// draw left top rounded corner
		BRect leftTopCorner(floorf(rect.left), floorf(rect.top),
			floorf(rect.left + leftTopRadius - frameWidth),
			floorf(rect.top + leftTopRadius - frameWidth));
		clipping.Exclude(leftTopCorner);
		BRect cornerRect(leftTopCorner);
		draw_round_corner_background_left_top(view, leftTopCorner,
			updateRect, bevelLightColor, fillGradient, bevelWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_TOP_BORDER) != 0 && (borders & B_RIGHT_BORDER) != 0
		&& rightTopRadius > 0) {
		// draw right top rounded corner
		BRect rightTopCorner(floorf(rect.right - rightTopRadius + frameWidth),
			floorf(rect.top), floorf(rect.right),
			floorf(rect.top + rightTopRadius - frameWidth));
		clipping.Exclude(rightTopCorner);
		BRect cornerRect(rightTopCorner);
		draw_round_corner_background_right_top(view, rightTopCorner,
			updateRect, bevelLightColor, bevelShadowColor, fillGradient,
			bevelWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& leftBottomRadius > 0) {
		// draw left bottom rounded corner
		BRect leftBottomCorner(floorf(rect.left),
			floorf(rect.bottom - leftBottomRadius + frameWidth),
			floorf(rect.left + leftBottomRadius - frameWidth),
			floorf(rect.bottom));
		clipping.Exclude(leftBottomCorner);
		BRect cornerRect(leftBottomCorner);
		draw_round_corner_background_left_bottom(view, leftBottomCorner,
			updateRect, bevelLightColor, bevelShadowColor, fillGradient,
			bevelWidth);
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_RIGHT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& rightBottomRadius > 0) {
		// draw right bottom rounded corner
		BRect rightBottomCorner(
			floorf(rect.right - rightBottomRadius + frameWidth),
			floorf(rect.bottom - rightBottomRadius + frameWidth),
			floorf(rect.right), floorf(rect.bottom));
		clipping.Exclude(rightBottomCorner);
		BRect cornerRect(rightBottomCorner);
		draw_round_corner_background_right_bottom(view, rightBottomCorner,
			updateRect, bevelShadowColor, fillGradient, bevelWidth);
		view->ClipToInverseRect(cornerRect);
	}

	// draw inner bevel

	if ((flags & B_ACTIVATED) != 0) {
		// shadow along left/top borders, then a softer one
		draw_frame(view, rect, bevelLightColor, bevelLightColor,
			bevelLightColor, bevelLightColor,
			borders & (B_LEFT_BORDER | B_TOP_BORDER), bevelWidth);
		draw_frame(view, rect, bevelShadowColor, bevelShadowColor,
			bevelShadowColor, bevelShadowColor,
			borders & (B_LEFT_BORDER | B_TOP_BORDER), line_width(3));
	} else {
		draw_frame(view, rect,
			bevelLightColor, bevelLightColor,
			bevelShadowColor, bevelShadowColor,
			buttonCornerColor, buttonCornerColor, borders, bevelWidth);
	}

	if (popupIndicator) {
		BRect indicatorRect(rect);
		rect.right -= ComposeSpacing(kButtonPopUpIndicatorWidth);
		indicatorRect.left = rect.right + 1 + 2 * unit;
			// 2 pixels for the separator at 100%

		// Even when depressed we want the pop-up indicator background and
		// separator to cover the area up to the top.
		if ((flags & B_ACTIVATED) != 0)
			indicatorRect.top -= bevelWidth;

		// draw the separator
		rgb_color separatorBaseColor = base;
		if ((flags & B_ACTIVATED) != 0)
			separatorBaseColor = tint_color(base, B_DARKEN_1_TINT);

		rgb_color separatorLightColor = _EdgeColor(separatorBaseColor,
			true, flags);
		rgb_color separatorShadowColor = _EdgeColor(separatorBaseColor,
			false, flags);

		view->BeginLineArray(2 * unit);

		for (int32 i = 0; i < unit; i++) {
			const float shadow = indicatorRect.left - 2 * unit + i;
			const float light = indicatorRect.left - unit + i;
			view->AddLine(BPoint(shadow, indicatorRect.top),
				BPoint(shadow, indicatorRect.bottom), separatorShadowColor);
			view->AddLine(BPoint(light, indicatorRect.top),
				BPoint(light, indicatorRect.bottom), separatorLightColor);
		}

		view->EndLineArray();

		// draw background and pop-up marker
		_DrawMenuFieldBackgroundInside(view, indicatorRect, updateRect,
			0.0f, rightTopRadius, 0.0f, rightBottomRadius, base, flags, 0);

		if ((flags & B_ACTIVATED) != 0)
			indicatorRect.top += bevelWidth;

		_DrawPopUpMarker(view, indicatorRect, base, flags);
	}

	// fill in the background
	view->FillRect(rect, fillGradient);
}


void
HaikuControlLook::_DrawPopUpMarker(BView* view, const BRect& rect,
	const rgb_color& base, uint32 flags)
{
	BPoint center(roundf((rect.left + rect.right) / 2.0),
		roundf((rect.top + rect.bottom) / 2.0));
	const float metric = roundf(rect.Width() * 3.125f) / 10.0f,
		offset = ceilf((metric * 0.2f) * 10.0f) / 10.0f;
	BPoint triangle[3];
	triangle[0] = center + BPoint(-metric, -offset);
	triangle[1] = center + BPoint(metric, -offset);
	triangle[2] = center + BPoint(0.0, metric * 0.8f);

	const uint32 viewFlags = view->Flags();
	view->SetFlags(viewFlags | B_SUBPIXEL_PRECISE);

	rgb_color markColor;
	if ((flags & B_DISABLED) != 0)
		markColor = tint_color(base, 1.35);
	else
		markColor = tint_color(base, 1.65);

	view->SetHighColor(markColor);
	view->FillTriangle(triangle[0], triangle[1], triangle[2]);

	view->SetFlags(viewFlags);
}


void
HaikuControlLook::_DrawMenuFieldBackgroundOutside(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	bool popupIndicator, uint32 flags)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// radii are given at 100%
	leftTopRadius = scaled(leftTopRadius);
	rightTopRadius = scaled(rightTopRadius);
	leftBottomRadius = scaled(leftBottomRadius);
	rightBottomRadius = scaled(rightBottomRadius);

	if (popupIndicator) {
		const float indicatorWidth = ComposeSpacing(kButtonPopUpIndicatorWidth);
		const float spacing = (indicatorWidth <= 11.0f) ? 1.0f : roundf(indicatorWidth / 11.0f);

		BRect leftRect(rect);
		leftRect.right -= indicatorWidth - spacing;

		BRect rightRect(rect);
		rightRect.left = rightRect.right - (indicatorWidth - spacing * 2);

		_DrawMenuFieldBackgroundInside(view, leftRect, updateRect,
			leftTopRadius, 0.0f, leftBottomRadius, 0.0f, base, flags,
			B_LEFT_BORDER | B_TOP_BORDER | B_BOTTOM_BORDER);

		_DrawMenuFieldBackgroundInside(view, rightRect, updateRect,
			0.0f, rightTopRadius, 0.0f, rightBottomRadius, base, flags,
			B_TOP_BORDER | B_RIGHT_BORDER | B_BOTTOM_BORDER);

		_DrawPopUpMarker(view, rightRect, base, flags);

		// draw a line on the left of the popup frame
		rgb_color bevelShadowColor = _BevelShadowColor(base, flags);
		view->SetHighColor(bevelShadowColor);
		BPoint leftTopCorner(floorf(rightRect.left - spacing),
			floorf(rightRect.top - spacing));
		BPoint leftBottomCorner(floorf(rightRect.left - spacing),
			floorf(rightRect.bottom + spacing));
		for (float i = 0; i < spacing; i++) {
			view->StrokeLine(leftTopCorner + BPoint(i, 0),
				leftBottomCorner + BPoint(i, 0));
		}

		rect = leftRect;
	} else {
		_DrawMenuFieldBackgroundInside(view, rect, updateRect, leftTopRadius,
			rightTopRadius, leftBottomRadius, rightBottomRadius, base, flags);
	}
}


void
HaikuControlLook::_DrawMenuFieldBackgroundInside(BView* view, BRect& rect,
	const BRect& updateRect, float leftTopRadius, float rightTopRadius,
	float leftBottomRadius, float rightBottomRadius, const rgb_color& base,
	uint32 flags, uint32 borders)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	// save the clipping constraints of the view
	view->PushState();

	// set clipping constraints to rect
	view->ClipToRect(rect);

	// frame colors
	rgb_color frameLightColor  = _FrameLightColor(base, flags);
	rgb_color frameShadowColor = _FrameShadowColor(base, flags);

	// indicator background color
	rgb_color indicatorBase;
	if ((borders & B_LEFT_BORDER) != 0)
		indicatorBase = base;
	else {
		if ((flags & B_DISABLED) != 0)
			indicatorBase = tint_color(base, 1.05);
		else
			indicatorBase = tint_color(base, 1.12);
	}

	// bevel colors
	rgb_color cornerColor = tint_color(indicatorBase, 0.85);
	rgb_color bevelColor1 = tint_color(indicatorBase, 0.3);
	rgb_color bevelColor2 = tint_color(indicatorBase, 0.5);
	rgb_color bevelColor3 = tint_color(indicatorBase, 1.03);

	if ((flags & B_DISABLED) != 0) {
		cornerColor = tint_color(indicatorBase, 0.8);
		bevelColor1 = tint_color(indicatorBase, 0.7);
		bevelColor2 = tint_color(indicatorBase, 0.8);
		bevelColor3 = tint_color(indicatorBase, 1.01);
	} else {
		cornerColor = tint_color(indicatorBase, 0.85);
		bevelColor1 = tint_color(indicatorBase, 0.3);
		bevelColor2 = tint_color(indicatorBase, 0.5);
		bevelColor3 = tint_color(indicatorBase, 1.03);
	}

	// the frame's edge and line are around the background, then the bevel
	const int32 edgeWidth = line_width(0);
	const int32 frameWidth = edgeWidth + line_width(1);
	const int32 bevelWidth = line_width(2);

	// surface top gradient
	BGradientLinear fillGradient;
	_MakeButtonGradient(fillGradient, rect, indicatorBase, flags);

	// rounded corners

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_TOP_BORDER) != 0
		&& leftTopRadius > 0) {
		// draw left top rounded corner
		BRect leftTopCorner(floorf(rect.left), floorf(rect.top),
			floorf(rect.left + leftTopRadius - frameWidth),
			floorf(rect.top + leftTopRadius - frameWidth));
		BRect cornerRect(leftTopCorner);

		view->PushState();
		view->ClipToRect(cornerRect);

		BRect ellipseRect(leftTopCorner);
		ellipseRect.InsetBy(edgeWidth - frameWidth,
			edgeWidth - frameWidth);
		ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
		ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

		// draw the frame (again)
		view->SetHighColor(frameLightColor);
		view->FillEllipse(ellipseRect);

		// draw the bevel and background
		draw_round_corner_background_left_top(view, leftTopCorner,
			updateRect, bevelColor1, fillGradient, bevelWidth);

		view->PopState();
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_TOP_BORDER) != 0 && (borders & B_RIGHT_BORDER) != 0
		&& rightTopRadius > 0) {
		// draw right top rounded corner
		BRect rightTopCorner(floorf(rect.right - rightTopRadius + frameWidth),
			floorf(rect.top), floorf(rect.right),
			floorf(rect.top + rightTopRadius - frameWidth));
		BRect cornerRect(rightTopCorner);

		view->PushState();
		view->ClipToRect(cornerRect);

		BRect ellipseRect(rightTopCorner);
		ellipseRect.InsetBy(edgeWidth - frameWidth,
			edgeWidth - frameWidth);
		ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
		ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

		// draw the frame (again)
		if (frameLightColor == frameShadowColor) {
			view->SetHighColor(frameLightColor);
			view->FillEllipse(ellipseRect);
		} else {
			BGradientLinear gradient;
			gradient.AddColor(frameLightColor, 0);
			gradient.AddColor(frameShadowColor, 255);
			gradient.SetStart(rightTopCorner.LeftTop());
			gradient.SetEnd(rightTopCorner.RightBottom());
			view->FillEllipse(ellipseRect, gradient);
		}

		// draw the bevel and background
		draw_round_corner_background_right_top(view, rightTopCorner,
			updateRect, bevelColor1, bevelColor3, fillGradient, bevelWidth);

		view->PopState();
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_LEFT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& leftBottomRadius > 0) {
		// draw left bottom rounded corner
		BRect leftBottomCorner(floorf(rect.left),
			floorf(rect.bottom - leftBottomRadius + frameWidth),
			floorf(rect.left + leftBottomRadius - frameWidth),
			floorf(rect.bottom));
		BRect cornerRect(leftBottomCorner);

		view->PushState();
		view->ClipToRect(cornerRect);

		BRect ellipseRect(leftBottomCorner);
		ellipseRect.InsetBy(edgeWidth - frameWidth,
			edgeWidth - frameWidth);
		ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
		ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

		// draw the frame (again)
		if (frameLightColor == frameShadowColor) {
			view->SetHighColor(frameLightColor);
			view->FillEllipse(ellipseRect);
		} else {
			BGradientLinear gradient;
			gradient.AddColor(frameLightColor, 0);
			gradient.AddColor(frameShadowColor, 255);
			gradient.SetStart(leftBottomCorner.LeftTop());
			gradient.SetEnd(leftBottomCorner.RightBottom());
			view->FillEllipse(ellipseRect, gradient);
		}

		// draw the bevel and background
		draw_round_corner_background_left_bottom(view, leftBottomCorner,
			updateRect, bevelColor2, bevelColor3, fillGradient, bevelWidth);

		view->PopState();
		view->ClipToInverseRect(cornerRect);
	}

	if ((borders & B_RIGHT_BORDER) != 0 && (borders & B_BOTTOM_BORDER) != 0
		&& rightBottomRadius > 0) {
		// draw right bottom rounded corner
		BRect rightBottomCorner(
			floorf(rect.right - rightBottomRadius + frameWidth),
			floorf(rect.bottom - rightBottomRadius + frameWidth),
			floorf(rect.right), floorf(rect.bottom));
		BRect cornerRect(rightBottomCorner);

		view->PushState();
		view->ClipToRect(cornerRect);

		BRect ellipseRect(rightBottomCorner);
		ellipseRect.InsetBy(edgeWidth - frameWidth,
			edgeWidth - frameWidth);
		ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
		ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

		// draw the frame (again)
		view->SetHighColor(frameShadowColor);
		view->FillEllipse(ellipseRect);

		// draw the bevel and background
		draw_round_corner_background_right_bottom(view, rightBottomCorner,
			updateRect, bevelColor3, fillGradient, bevelWidth);

		view->PopState();
		view->ClipToInverseRect(cornerRect);
	}

	// draw the bevel
	draw_frame(view, rect,
		bevelColor2, bevelColor1,
		bevelColor3, bevelColor3,
		cornerColor, cornerColor,
		borders, bevelWidth);

	// fill in the background
	view->FillRect(rect, fillGradient);

	// restore the clipping constraints of the view
	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerLeftTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor,
	const rgb_color& bevelColor, const BGradientLinear& fillGradient)
{
	_DrawRoundCornerFrameLeftTop(view, cornerRect, updateRect,
		background, edgeColor, frameColor);
	_DrawRoundCornerBackgroundLeftTop(view, cornerRect, updateRect,
		bevelColor, fillGradient);
}


static void
draw_round_corner_frame_left_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor, int32 edgeWidth,
	int32 frameWidth)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	// background
	view->SetHighColor(background);
	view->FillRect(cornerRect);

	// outer edge
	BRect ellipseRect(cornerRect);
	ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
	ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

	view->SetHighColor(edgeColor);
	view->FillEllipse(ellipseRect);

	// frame
	ellipseRect.InsetBy(edgeWidth, edgeWidth);
	cornerRect.left += edgeWidth;
	cornerRect.top += edgeWidth;
	view->SetHighColor(frameColor);
	view->FillEllipse(ellipseRect);

	// prepare for bevel
	cornerRect.left += frameWidth;
	cornerRect.top += frameWidth;

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerFrameLeftTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor)
{
	draw_round_corner_frame_left_top(view, cornerRect, updateRect, background,
		edgeColor, frameColor, 1, 1);
}


static void
draw_round_corner_background_left_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient, int32 width)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	BRect ellipseRect(cornerRect);
	ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
	ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

	// bevel
	view->SetHighColor(bevelColor);
	view->FillEllipse(ellipseRect);

	// gradient
	ellipseRect.InsetBy(width, width);
	view->FillEllipse(ellipseRect, fillGradient);

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerBackgroundLeftTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient)
{
	draw_round_corner_background_left_top(view, cornerRect, updateRect,
		bevelColor, fillGradient, 1);
}


void
HaikuControlLook::_DrawRoundCornerRightTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeTopColor, const rgb_color& edgeRightColor,
	const rgb_color& frameTopColor, const rgb_color& frameRightColor,
	const rgb_color& bevelTopColor, const rgb_color& bevelRightColor,
	const BGradientLinear& fillGradient)
{
	_DrawRoundCornerFrameRightTop(view, cornerRect, updateRect,
		background, edgeTopColor, edgeRightColor, frameTopColor,
		frameRightColor);
	_DrawRoundCornerBackgroundRightTop(view, cornerRect, updateRect,
		bevelTopColor, bevelRightColor, fillGradient);
}


static void
draw_round_corner_frame_right_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeTopColor, const rgb_color& edgeRightColor,
	const rgb_color& frameTopColor, const rgb_color& frameRightColor,
	int32 edgeWidth, int32 frameWidth)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	// background
	view->SetHighColor(background);
	view->FillRect(cornerRect);

	// outer edge
	BRect ellipseRect(cornerRect);
	ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
	ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

	BGradientLinear gradient;
	gradient.AddColor(edgeTopColor, 0);
	gradient.AddColor(edgeRightColor, 255);
	gradient.SetStart(cornerRect.LeftTop());
	gradient.SetEnd(cornerRect.RightBottom());
	view->FillEllipse(ellipseRect, gradient);

	// frame
	ellipseRect.InsetBy(edgeWidth, edgeWidth);
	cornerRect.right -= edgeWidth;
	cornerRect.top += edgeWidth;
	if (frameTopColor == frameRightColor) {
		view->SetHighColor(frameTopColor);
		view->FillEllipse(ellipseRect);
	} else {
		gradient.SetColor(0, frameTopColor);
		gradient.SetColor(1, frameRightColor);
		gradient.SetStart(cornerRect.LeftTop());
		gradient.SetEnd(cornerRect.RightBottom());
		view->FillEllipse(ellipseRect, gradient);
	}

	// prepare for bevel
	cornerRect.right -= frameWidth;
	cornerRect.top += frameWidth;

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerFrameRightTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeTopColor, const rgb_color& edgeRightColor,
	const rgb_color& frameTopColor, const rgb_color& frameRightColor)
{
	draw_round_corner_frame_right_top(view, cornerRect, updateRect, background,
		edgeTopColor, edgeRightColor, frameTopColor, frameRightColor, 1, 1);
}


static void
draw_round_corner_background_right_top(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelTopColor,
	const rgb_color& bevelRightColor, const BGradientLinear& fillGradient,
	int32 width)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	BRect ellipseRect(cornerRect);
	ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
	ellipseRect.bottom = ellipseRect.top + ellipseRect.Height() * 2;

	// bevel
	BGradientLinear gradient;
	gradient.AddColor(bevelTopColor, 0);
	gradient.AddColor(bevelRightColor, 255);
	gradient.SetStart(cornerRect.LeftTop());
	gradient.SetEnd(cornerRect.RightBottom());
	view->FillEllipse(ellipseRect, gradient);

	// gradient
	ellipseRect.InsetBy(width, width);
	view->FillEllipse(ellipseRect, fillGradient);

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerBackgroundRightTop(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelTopColor,
	const rgb_color& bevelRightColor, const BGradientLinear& fillGradient)
{
	draw_round_corner_background_right_top(view, cornerRect, updateRect,
		bevelTopColor, bevelRightColor, fillGradient, 1);
}


void
HaikuControlLook::_DrawRoundCornerLeftBottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeLeftColor, const rgb_color& edgeBottomColor,
	const rgb_color& frameLeftColor, const rgb_color& frameBottomColor,
	const rgb_color& bevelLeftColor, const rgb_color& bevelBottomColor,
	const BGradientLinear& fillGradient)
{
	_DrawRoundCornerFrameLeftBottom(view, cornerRect, updateRect,
		background, edgeLeftColor, edgeBottomColor, frameLeftColor,
		frameBottomColor);
	_DrawRoundCornerBackgroundLeftBottom(view, cornerRect, updateRect,
		bevelLeftColor, bevelBottomColor, fillGradient);
}


static void
draw_round_corner_frame_left_bottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeLeftColor, const rgb_color& edgeBottomColor,
	const rgb_color& frameLeftColor, const rgb_color& frameBottomColor,
	int32 edgeWidth, int32 frameWidth)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	// background
	view->SetHighColor(background);
	view->FillRect(cornerRect);

	// outer edge
	BRect ellipseRect(cornerRect);
	ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
	ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

	BGradientLinear gradient;
	gradient.AddColor(edgeLeftColor, 0);
	gradient.AddColor(edgeBottomColor, 255);
	gradient.SetStart(cornerRect.LeftTop());
	gradient.SetEnd(cornerRect.RightBottom());
	view->FillEllipse(ellipseRect, gradient);

	// frame
	ellipseRect.InsetBy(edgeWidth, edgeWidth);
	cornerRect.left += edgeWidth;
	cornerRect.bottom -= edgeWidth;
	if (frameLeftColor == frameBottomColor) {
		view->SetHighColor(frameLeftColor);
		view->FillEllipse(ellipseRect);
	} else {
		gradient.SetColor(0, frameLeftColor);
		gradient.SetColor(1, frameBottomColor);
		gradient.SetStart(cornerRect.LeftTop());
		gradient.SetEnd(cornerRect.RightBottom());
		view->FillEllipse(ellipseRect, gradient);
	}

	// prepare for bevel
	cornerRect.left += frameWidth;
	cornerRect.bottom -= frameWidth;

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerFrameLeftBottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeLeftColor, const rgb_color& edgeBottomColor,
	const rgb_color& frameLeftColor, const rgb_color& frameBottomColor)
{
	draw_round_corner_frame_left_bottom(view, cornerRect, updateRect,
		background, edgeLeftColor, edgeBottomColor, frameLeftColor,
		frameBottomColor, 1, 1);
}


static void
draw_round_corner_background_left_bottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelLeftColor,
	const rgb_color& bevelBottomColor, const BGradientLinear& fillGradient,
	int32 width)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	BRect ellipseRect(cornerRect);
	ellipseRect.right = ellipseRect.left + ellipseRect.Width() * 2;
	ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

	// bevel
	BGradientLinear gradient;
	gradient.AddColor(bevelLeftColor, 0);
	gradient.AddColor(bevelBottomColor, 255);
	gradient.SetStart(cornerRect.LeftTop());
	gradient.SetEnd(cornerRect.RightBottom());
	view->FillEllipse(ellipseRect, gradient);

	// gradient
	ellipseRect.InsetBy(width, width);
	view->FillEllipse(ellipseRect, fillGradient);

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerBackgroundLeftBottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& bevelLeftColor,
	const rgb_color& bevelBottomColor, const BGradientLinear& fillGradient)
{
	draw_round_corner_background_left_bottom(view, cornerRect, updateRect,
		bevelLeftColor, bevelBottomColor, fillGradient, 1);
}


void
HaikuControlLook::_DrawRoundCornerRightBottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor,
	const rgb_color& bevelColor, const BGradientLinear& fillGradient)
{
	_DrawRoundCornerFrameRightBottom(view, cornerRect, updateRect,
		background, edgeColor, frameColor);
	_DrawRoundCornerBackgroundRightBottom(view, cornerRect, updateRect,
		bevelColor, fillGradient);
}


static void
draw_round_corner_frame_right_bottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor, int32 edgeWidth,
	int32 frameWidth)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	// background
	view->SetHighColor(background);
	view->FillRect(cornerRect);

	// outer edge
	BRect ellipseRect(cornerRect);
	ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
	ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

	view->SetHighColor(edgeColor);
	view->FillEllipse(ellipseRect);

	// frame
	ellipseRect.InsetBy(edgeWidth, edgeWidth);
	cornerRect.right -= edgeWidth;
	cornerRect.bottom -= edgeWidth;
	view->SetHighColor(frameColor);
	view->FillEllipse(ellipseRect);

	// prepare for bevel
	cornerRect.right -= frameWidth;
	cornerRect.bottom -= frameWidth;

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerFrameRightBottom(BView* view, BRect& cornerRect,
	const BRect& updateRect, const rgb_color& background,
	const rgb_color& edgeColor, const rgb_color& frameColor)
{
	draw_round_corner_frame_right_bottom(view, cornerRect, updateRect,
		background, edgeColor, frameColor, 1, 1);
}


static void
draw_round_corner_background_right_bottom(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient, int32 width)
{
	view->PushState();

	// constrain clipping region to corner
	view->ClipToRect(cornerRect);

	BRect ellipseRect(cornerRect);
	ellipseRect.left = ellipseRect.right - ellipseRect.Width() * 2;
	ellipseRect.top = ellipseRect.bottom - ellipseRect.Height() * 2;

	// bevel
	view->SetHighColor(bevelColor);
	view->FillEllipse(ellipseRect);

	// gradient
	ellipseRect.InsetBy(width, width);
	view->FillEllipse(ellipseRect, fillGradient);

	view->PopState();
}


void
HaikuControlLook::_DrawRoundCornerBackgroundRightBottom(BView* view,
	BRect& cornerRect, const BRect& updateRect, const rgb_color& bevelColor,
	const BGradientLinear& fillGradient)
{
	draw_round_corner_background_right_bottom(view, cornerRect, updateRect,
		bevelColor, fillGradient, 1);
}


/*!	HaikuControlLook::_DrawRoundBarCorner(), with the insets of the edge
	and the frame ring multiplied by their widths.
*/
static void
draw_round_bar_corner(BView* view, BRect& rect,
	const rgb_color& edgeLightColor, const rgb_color& edgeShadowColor,
	const rgb_color& frameLightColor, const rgb_color& frameShadowColor,
	const rgb_color& fillLightColor, const rgb_color& fillShadowColor,
	float leftInset, float topInset, float rightInset, float bottomInset,
	orientation orientation, int32 edgeWidth, int32 frameWidth)
{
	BGradientLinear gradient;
	gradient.AddColor(edgeShadowColor, 0);
	gradient.AddColor(edgeLightColor, 255);
	gradient.SetStart(rect.LeftTop());
	if (orientation == B_HORIZONTAL)
		gradient.SetEnd(rect.LeftBottom());
	else
		gradient.SetEnd(rect.RightTop());

	view->FillEllipse(rect, gradient);

	rect.left += leftInset * edgeWidth;
	rect.top += topInset * edgeWidth;
	rect.right += rightInset * edgeWidth;
	rect.bottom += bottomInset * edgeWidth;

	gradient.MakeEmpty();
	gradient.AddColor(frameShadowColor, 0);
	gradient.AddColor(frameLightColor, 255);
	gradient.SetStart(rect.LeftTop());
	if (orientation == B_HORIZONTAL)
		gradient.SetEnd(rect.LeftBottom());
	else
		gradient.SetEnd(rect.RightTop());

	view->FillEllipse(rect, gradient);

	rect.left += leftInset * frameWidth;
	rect.top += topInset * frameWidth;
	rect.right += rightInset * frameWidth;
	rect.bottom += bottomInset * frameWidth;

	gradient.MakeEmpty();
	gradient.AddColor(fillShadowColor, 0);
	gradient.AddColor(fillLightColor, 255);
	gradient.SetStart(rect.LeftTop());
	if (orientation == B_HORIZONTAL)
		gradient.SetEnd(rect.LeftBottom());
	else
		gradient.SetEnd(rect.RightTop());

	view->FillEllipse(rect, gradient);
}


void
HaikuControlLook::_DrawRoundBarCorner(BView* view, BRect& rect,
	const BRect& updateRect,
	const rgb_color& edgeLightColor, const rgb_color& edgeShadowColor,
	const rgb_color& frameLightColor, const rgb_color& frameShadowColor,
	const rgb_color& fillLightColor, const rgb_color& fillShadowColor,
	float leftInset, float topInset, float rightInset, float bottomInset,
	orientation orientation)
{
	if (!ShouldDraw(view, rect, updateRect))
		return;

	draw_round_bar_corner(view, rect, edgeLightColor, edgeShadowColor,
		frameLightColor, frameShadowColor, fillLightColor, fillShadowColor,
		leftInset, topInset, rightInset, bottomInset, orientation, 1, 1);
}


rgb_color
HaikuControlLook::_EdgeColor(const rgb_color& base, bool shadow, uint32 flags)
{
	rgb_color edgeColor;

	if ((flags & B_BLEND_FRAME) != 0) {
		uint8 alpha = 20;
		uint8 value = shadow ? 0 : 255;
		if ((flags & B_DEFAULT_BUTTON) != 0) {
			if ((flags & B_DISABLED) != 0) {
				alpha = (uint8)(alpha * 0.3);
				value = (uint8)(value * 0.9);
			} else
				alpha = (uint8)(alpha * 0.8);
		} else {
			if ((flags & B_DISABLED) != 0)
				alpha = 0;
		}

		edgeColor = (rgb_color){ value, value, value, alpha };
	} else {
		float tint = shadow ? 1.0735 : 0.59;
		if ((flags & B_DEFAULT_BUTTON) != 0) {
			if ((flags & B_DISABLED) != 0)
				tint = B_NO_TINT + (tint - B_NO_TINT) * 0.3;
			else
				tint = (tint + 1.245f /* darken "< 2" */) / 2;
		} else {
			if ((flags & B_DISABLED) != 0)
				tint = B_NO_TINT;
		}

		edgeColor = tint_color(base, tint);
	}

	return edgeColor;
}


rgb_color
HaikuControlLook::_FrameLightColor(const rgb_color& base, uint32 flags)
{
	if ((flags & B_FOCUSED) != 0)
		return ui_color(B_KEYBOARD_NAVIGATION_COLOR);

	if ((flags & B_ACTIVATED) != 0)
		return _FrameShadowColor(base, flags & ~B_ACTIVATED);

	rgb_color frameLightColor;

	if ((flags & B_DISABLED) != 0) {
		// TODO: B_BLEND_FRAME
		frameLightColor = tint_color(base, 1.145);

		if ((flags & B_DEFAULT_BUTTON) != 0)
			frameLightColor = tint_color(frameLightColor, 1.14);
	} else {
		if ((flags & B_BLEND_FRAME) != 0)
			frameLightColor = (rgb_color){ 0, 0, 0, 75 };
		else
			frameLightColor = tint_color(base, 1.35);

		if ((flags & B_DEFAULT_BUTTON) != 0)
			frameLightColor = tint_color(frameLightColor, 1.35);
	}

	return frameLightColor;
}


rgb_color
HaikuControlLook::_FrameShadowColor(const rgb_color& base, uint32 flags)
{
	if ((flags & B_FOCUSED) != 0)
		return ui_color(B_KEYBOARD_NAVIGATION_COLOR);

	if ((flags & B_ACTIVATED) != 0)
		return _FrameLightColor(base, flags & ~B_ACTIVATED);

	rgb_color frameShadowColor;

	if ((flags & B_DISABLED) != 0) {
		// TODO: B_BLEND_FRAME
		frameShadowColor = tint_color(base, 1.26);

		if ((flags & B_DEFAULT_BUTTON) != 0) {
			frameShadowColor = tint_color(base, 1.145);
			frameShadowColor = tint_color(frameShadowColor, 1.12);
		}
	} else {
		if ((flags & B_DEFAULT_BUTTON) != 0) {
			if ((flags & B_BLEND_FRAME) != 0)
				frameShadowColor = (rgb_color){ 0, 0, 0, 75 };
			else
				frameShadowColor = tint_color(base, 1.33);

			frameShadowColor = tint_color(frameShadowColor, 1.5);
		} else {
			if ((flags & B_BLEND_FRAME) != 0)
				frameShadowColor = (rgb_color){ 0, 0, 0, 95 };
			else
				frameShadowColor = tint_color(base, 1.485);
		}
	}

	return frameShadowColor;
}


rgb_color
HaikuControlLook::_BevelLightColor(const rgb_color& base, uint32 flags)
{
	rgb_color bevelLightColor;

	if ((flags & B_ACTIVATED) != 0)
		bevelLightColor = tint_color(base, 1.17);
	else if ((flags & B_DISABLED) != 0)
		bevelLightColor = tint_color(base, B_LIGHTEN_1_TINT);
	else
		bevelLightColor = tint_color(base, 0.2);

	return bevelLightColor;
}


rgb_color
HaikuControlLook::_BevelShadowColor(const rgb_color& base, uint32 flags)
{
	rgb_color bevelShadowColor;

	if ((flags & B_ACTIVATED) != 0)
		bevelShadowColor = tint_color(base, 1.17);
	else if ((flags & B_DISABLED) != 0)
		bevelShadowColor = base;
	else
		bevelShadowColor = tint_color(base, 1.105);

	return bevelShadowColor;
}


void
HaikuControlLook::_FillGradient(BView* view, const BRect& rect,
	const rgb_color& base, float topTint, float bottomTint,
	orientation orientation)
{
	BGradientLinear gradient;
	_MakeGradient(gradient, rect, base, topTint, bottomTint, orientation);
	view->FillRect(rect, gradient);
}


void
HaikuControlLook::_FillGlossyGradient(BView* view, const BRect& rect,
	const rgb_color& base, float topTint, float middle1Tint,
	float middle2Tint, float bottomTint, orientation orientation)
{
	BGradientLinear gradient;
	_MakeGlossyGradient(gradient, rect, base, topTint, middle1Tint,
		middle2Tint, bottomTint, orientation);
	view->FillRect(rect, gradient);
}


void
HaikuControlLook::_MakeGradient(BGradientLinear& gradient, const BRect& rect,
	const rgb_color& base, float topTint, float bottomTint,
	orientation orientation) const
{
	gradient.AddColor(tint_color(base, topTint), 0);
	gradient.AddColor(tint_color(base, bottomTint), 255);
	gradient.SetStart(rect.LeftTop());
	if (orientation == B_HORIZONTAL)
		gradient.SetEnd(rect.LeftBottom());
	else
		gradient.SetEnd(rect.RightTop());
}


void
HaikuControlLook::_MakeGlossyGradient(BGradientLinear& gradient, const BRect& rect,
	const rgb_color& base, float topTint, float middle1Tint,
	float middle2Tint, float bottomTint,
	orientation orientation) const
{
	gradient.AddColor(tint_color(base, topTint), 0);
	gradient.AddColor(tint_color(base, middle1Tint), 132);
	gradient.AddColor(tint_color(base, middle2Tint), 136);
	gradient.AddColor(tint_color(base, bottomTint), 255);
	gradient.SetStart(rect.LeftTop());
	if (orientation == B_HORIZONTAL)
		gradient.SetEnd(rect.LeftBottom());
	else
		gradient.SetEnd(rect.RightTop());
}


void
HaikuControlLook::_MakeButtonGradient(BGradientLinear& gradient, BRect& rect,
	const rgb_color& base, uint32 flags, orientation orientation) const
{
	float topTint = 0.6;
	float middleTint1 = 0.75;
	float middleTint2 = 0.9;
	float bottomTint = 1.01;

	if ((flags & B_ACTIVATED) != 0) {
		topTint = 1.135;
		bottomTint = 1.105;
	}

	if ((flags & B_DISABLED) != 0) {
		topTint = (topTint + B_NO_TINT) / 2;
		middleTint1 = (middleTint1 + B_NO_TINT) / 2;
		middleTint2 = (middleTint2 + B_NO_TINT) / 2;
		bottomTint = (bottomTint + B_NO_TINT) / 2;
	} else if ((flags & B_HOVER) != 0) {
		topTint *= kHoverTintFactor;
		middleTint1 *= kHoverTintFactor;
		middleTint2 *= kHoverTintFactor;
		bottomTint *= kHoverTintFactor;
	}

	if ((flags & B_ACTIVATED) != 0) {
		_MakeGradient(gradient, rect, base, topTint, bottomTint, orientation);
	} else {
		_MakeGlossyGradient(gradient, rect, base, topTint, middleTint1,
			middleTint2, bottomTint, orientation);
	}
}


bool
HaikuControlLook::_RadioButtonAndCheckBoxMarkColor(const rgb_color& base,
	rgb_color& color, uint32 flags) const
{
	if ((flags & (B_ACTIVATED | B_PARTIALLY_ACTIVATED | B_CLICKED)) == 0) {
		// no mark to be drawn at all
		return false;
	}

	color = ui_color(B_CONTROL_MARK_COLOR);

	float mix = 1.0;

	if ((flags & B_DISABLED) != 0) {
		// activated, but disabled
		mix = 0.4;
	} else if ((flags & B_CLICKED) != 0) {
		if ((flags & B_ACTIVATED) != 0) {
			// losing activation
			mix = 0.7;
		} else {
			// becoming activated (or losing partial activation)
			mix = 0.3;
		}
	} else {
		// simply activated or partially activated
	}

	color.red = uint8(color.red * mix + base.red * (1.0 - mix));
	color.green = uint8(color.green * mix + base.green * (1.0 - mix));
	color.blue = uint8(color.blue * mix + base.blue * (1.0 - mix));

	return true;
}

//!	The look whose virtual methods this one calls: itself, or the one wrapping
//	it.
BControlLook*
HaikuControlLook::_Outer() const
{
	BControlLook* outer;
	memcpy(&outer, _reserved, sizeof(outer));
	return outer != NULL ? outer : const_cast<HaikuControlLook*>(this);
}


} // namespace BPrivate


/*!	Returns a new default control look, for a look add-on that wraps it
	instead of subclassing the private HaikuControlLook. \a outer is the
	add-on's look; the caller owns the returned look and deletes it.
*/
extern "C" BControlLook*
create_default_control_look(BControlLook* outer)
{
	return new(std::nothrow) BPrivate::HaikuControlLook(outer);
}
