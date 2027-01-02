/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef TOOL_BAR_UTILS_H
#define TOOL_BAR_UTILS_H


#include <ToolBar.h>


class ToolBarUtils {
public:
	/*!	Adds a button with one of the icons of ToolBarIcons.rdef. The name is
		shown instead, should the icon be missing.
	*/
	static	void				AddAction(BToolBar* toolBar, uint32 command,
									BHandler* target, const char* iconName,
									const char* toolTip);
};


#endif	// TOOL_BAR_UTILS_H
