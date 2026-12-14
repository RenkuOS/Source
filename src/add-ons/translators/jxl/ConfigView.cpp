/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.cpp
 */

#include "ConfigView.h"
#include "JXLTranslator.h"

#include <Catalog.h>
#include <LayoutBuilder.h>
#include <StringView.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView(uint32 flags)
	: BView("JXLTranslator Settings", flags)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* title = new BStringView("title",
		B_TRANSLATE("JPEG XL image translator"));
	title->SetFont(be_bold_font);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(title)
		.AddGlue()
		.SetInsets(B_USE_DEFAULT_SPACING);
}


ConfigView::~ConfigView()
{
}
