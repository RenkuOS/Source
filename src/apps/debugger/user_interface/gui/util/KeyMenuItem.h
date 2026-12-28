/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef KEY_MENU_ITEM_H
#define KEY_MENU_ITEM_H


#include <MenuItem.h>
#include <String.h>


/*!	A menu item that shows a key without the command key, like "F5", which the
	window has to handle itself.
*/
class KeyMenuItem : public BMenuItem {
public:
								KeyMenuItem(const char* label, uint32 what,
									const char* key);

protected:
	virtual	void				GetContentSize(float* _width, float* _height);
	virtual	void				DrawContent();

private:
			BString				fKey;
};


#endif	// KEY_MENU_ITEM_H
