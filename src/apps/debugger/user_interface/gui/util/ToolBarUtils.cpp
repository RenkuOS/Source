/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "ToolBarUtils.h"

#include <Application.h>
#include <Bitmap.h>
#include <ControlLook.h>
#include <IconUtils.h>
#include <Resources.h>
#include <String.h>


static const int32 kIconSize = 20;


/*static*/ void
ToolBarUtils::AddAction(BToolBar* toolBar, uint32 command, BHandler* target,
	const char* iconName, const char* toolTip)
{
	BString resourceName("tool bar: ");
	resourceName << iconName;

	size_t size = 0;
	const void* data = be_app->AppResources()->LoadResource(
		B_VECTOR_ICON_TYPE, resourceName, &size);

	BBitmap icon(BRect(B_ORIGIN, BControlLook::ComposeIconSize(kIconSize)),
		B_RGBA32);
	bool hasIcon = data != NULL && icon.InitCheck() == B_OK
		&& BIconUtils::GetVectorIcon((const uint8*)data, size, &icon) == B_OK;

	// The button makes a copy of the icon.
	toolBar->AddAction(command, target, hasIcon ? &icon : NULL, toolTip,
		hasIcon ? NULL : iconName);
}
