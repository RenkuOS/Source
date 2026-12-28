/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "KeyMenuItem.h"

#include <Menu.h>
#include <Message.h>


static const float kKeyDistance = 24;
static const float kRightMargin = 14;
	// what menus leave for the symbol of a submenu


KeyMenuItem::KeyMenuItem(const char* label, uint32 what, const char* key)
	:
	BMenuItem(label, new BMessage(what)),
	fKey(key)
{
}


void
KeyMenuItem::GetContentSize(float* _width, float* _height)
{
	BMenuItem::GetContentSize(_width, _height);
	if (_width != NULL && Menu() != NULL)
		*_width += kKeyDistance + Menu()->StringWidth(fKey);
}


void
KeyMenuItem::DrawContent()
{
	BMenu* menu = Menu();
	BPoint location = ContentLocation();
	font_height height;
	menu->GetFontHeight(&height);

	BMenuItem::DrawContent();
	menu->DrawString(fKey, BPoint(
		Frame().right - kRightMargin - menu->StringWidth(fKey),
		location.y + height.ascent));
}
