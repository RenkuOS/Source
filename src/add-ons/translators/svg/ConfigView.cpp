/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.cpp
 */

#include "ConfigView.h"
#include "SVGTranslator.h"
#include "config.h"

#include <Catalog.h>
#include <LayoutBuilder.h>
#include <String.h>
#include <StringView.h>

#include <stdio.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView(uint32 flags)
	:
	BView("SVGTranslator Settings", flags)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* title = new BStringView("title",
		B_TRANSLATE("SVG image translator"));
	title->SetFont(be_bold_font);

	char versionString[256];
	snprintf(versionString, sizeof(versionString), "v%d.%d.%d, %s",
		static_cast<int>(B_TRANSLATION_MAJOR_VERSION(SVG_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_MINOR_VERSION(SVG_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_REVISION_VERSION(
			SVG_TRANSLATOR_VERSION)),
		__DATE__);
	BStringView* version = new BStringView("version", versionString);
	BStringView* copyright = new BStringView("copyright",
		B_UTF8_COPYRIGHT "2026 Akakor");

	BString libraryInfo = B_TRANSLATE("Based on ThorVG %version%");
	libraryInfo.ReplaceAll("%version%", THORVG_VERSION_STRING);
	BStringView* library = new BStringView("library", libraryInfo.String());
	BStringView* libraryCopyright = new BStringView("library copyright",
		B_UTF8_COPYRIGHT "2020 - 2026 ThorVG Project");
	BStringView* freeTypeCopyright = new BStringView("FreeType copyright",
		"Portions " B_UTF8_COPYRIGHT " The FreeType Project");

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(version)
		.Add(copyright)
		.AddGlue()
		.Add(library)
		.Add(libraryCopyright)
		.Add(freeTypeCopyright);
}


ConfigView::~ConfigView()
{
}
