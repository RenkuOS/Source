/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */


#include "AccentSwatchButton.h"

#include <math.h>

#include <AppearanceTheme.h>
#include <Font.h>
#include <InterfaceDefs.h>


AccentSwatchButton::AccentSwatchButton(const char* name, const char* label,
	rgb_color color, BMessage* message)
	:
	BControl(name, label, message,
		B_WILL_DRAW | B_NAVIGABLE | B_FULL_UPDATE_ON_RESIZE
			| B_SUBPIXEL_PRECISE),
	fColor(color),
	fHover(false),
	fTracking(false)
{
	fColor.alpha = 255;
	if (label != NULL)
		SetToolTip(label);
}


AccentSwatchButton::~AccentSwatchButton()
{
}


void
AccentSwatchButton::AttachedToWindow()
{
	BControl::AttachedToWindow();
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	SetLowUIColor(B_PANEL_BACKGROUND_COLOR);
}


void
AccentSwatchButton::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetLowUIColor(B_PANEL_BACKGROUND_COLOR);
	FillRect(bounds, B_SOLID_LOW);

	PushState();
	SetDrawingMode(B_OP_ALPHA);

	const float radius = floorf(bounds.Width() * 0.22f);

	// Keyboard focus ring
	if (IsFocus() && IsEnabled()) {
		BRect focusRect = bounds.InsetByCopy(1.0f, 1.0f);
		SetHighUIColor(B_KEYBOARD_NAVIGATION_COLOR);
		SetPenSize(1.5f);
		StrokeRoundRect(focusRect, radius + 1.5f, radius + 1.5f);
	}

	// Swatch chip
	BRect chipRect = bounds.InsetByCopy(3.0f, 3.0f);
	rgb_color fill = fColor;
	if (!IsEnabled())
		fill = disable_color(fill, ui_color(B_PANEL_BACKGROUND_COLOR));
	else if (fTracking)
		fill = tint_color(fill, B_DARKEN_1_TINT);

	SetHighColor(fill);
	FillRoundRect(chipRect, radius, radius);

	// Crisp contrasting border (stronger on hover or selection)
	rgb_color panelBg = ui_color(B_PANEL_BACKGROUND_COLOR);
	rgb_color border;
	if (fHover && IsEnabled())
		border = ui_color(B_PANEL_TEXT_COLOR);
	else if (panelBg.IsDark())
		border = tint_color(fill, B_LIGHTEN_2_TINT);
	else
		border = tint_color(fill, B_DARKEN_2_TINT);

	SetHighColor(border);
	SetPenSize(1.0f);
	StrokeRoundRect(chipRect, radius, radius);

	// Crisp checkmark when active
	if (Value() == B_CONTROL_ON) {
		rgb_color checkColor
			= BPrivate::AppearanceTheme::ContrastingTextFor(fill);
		SetHighColor(checkColor);
		SetPenSize(max_c(1.8f, chipRect.Width() * 0.11f));
		SetLineMode(B_ROUND_CAP, B_ROUND_JOIN);

		const float w = chipRect.Width();
		const float h = chipRect.Height();
		BPoint p1(chipRect.left + w * 0.26f, chipRect.top + h * 0.54f);
		BPoint p2(chipRect.left + w * 0.43f, chipRect.top + h * 0.71f);
		BPoint p3(chipRect.left + w * 0.75f, chipRect.top + h * 0.31f);
		StrokeLine(p1, p2);
		StrokeLine(p2, p3);
	}
	PopState();
}


void
AccentSwatchButton::MouseDown(BPoint where)
{
	if (!IsEnabled())
		return;

	fTracking = true;
	SetMouseEventMask(B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
	Invalidate();
}


void
AccentSwatchButton::MouseUp(BPoint where)
{
	if (!fTracking)
		return;

	fTracking = false;
	Invalidate();
	if (Bounds().Contains(where) && IsEnabled())
		Invoke();
}


void
AccentSwatchButton::MouseMoved(BPoint where, uint32 transit,
	const BMessage* dragMessage)
{
	bool hover = (transit == B_ENTERED_VIEW || transit == B_INSIDE_VIEW)
		&& Bounds().Contains(where);
	if (hover != fHover) {
		fHover = hover;
		Invalidate();
	}
}


void
AccentSwatchButton::KeyDown(const char* bytes, int32 numBytes)
{
	if (numBytes == 1 && (bytes[0] == B_SPACE || bytes[0] == B_ENTER)) {
		if (IsEnabled())
			Invoke();
		return;
	}
	BControl::KeyDown(bytes, numBytes);
}


BSize
AccentSwatchButton::MinSize()
{
	float dim = _SwatchDimension();
	return BSize(dim, dim);
}


BSize
AccentSwatchButton::MaxSize()
{
	return MinSize();
}


BSize
AccentSwatchButton::PreferredSize()
{
	return MinSize();
}


float
AccentSwatchButton::_SwatchDimension() const
{
	float fontSize = be_plain_font->Size();
	return ceilf(max_c(22.0f, fontSize * 2.0f));
}
