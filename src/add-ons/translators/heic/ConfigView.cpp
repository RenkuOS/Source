/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.cpp
 */

#include "ConfigView.h"

#include <Catalog.h>
#include <LayoutBuilder.h>
#include <StringView.h>

#include <stdio.h>

#include "HEICTranslator.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView(uint32 flags)
	:
	BView("HEICTranslator Settings", flags)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* title = new BStringView("title",
		B_TRANSLATE("HEIC image translator"));
	title->SetFont(be_bold_font);

	char versionString[256];
	snprintf(versionString, sizeof(versionString), "v%d.%d.%d, %s",
		static_cast<int>(B_TRANSLATION_MAJOR_VERSION(HEIC_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_MINOR_VERSION(HEIC_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_REVISION_VERSION(
			HEIC_TRANSLATOR_VERSION)),
		__DATE__);
	BStringView* version = new BStringView("version", versionString);
	BStringView* copyright = new BStringView("copyright",
		B_UTF8_COPYRIGHT "2026 Akakor");

	BStringView* decoder = new BStringView("decoder",
		B_TRANSLATE("Based on the HEVC decoder of hevc.js"));
	BStringView* decoderCopyright = new BStringView("decoder copyright",
		B_UTF8_COPYRIGHT "2025 Thibaut Lion");
	BStringView* decoderCopyright2 = new BStringView("decoder copyright 2",
		B_UTF8_COPYRIGHT "2026 Lion informatique et Développement (LID)");

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(version)
		.Add(copyright)
		.AddGlue()
		.Add(decoder)
		.Add(decoderCopyright)
		.Add(decoderCopyright2);
}


ConfigView::~ConfigView()
{
}
