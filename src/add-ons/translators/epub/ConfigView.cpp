/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "ConfigView.h"

#include <stdio.h>

#include <Catalog.h>
#include <LayoutBuilder.h>
#include <String.h>
#include <StringView.h>

#include <zlib.h>

#include "EPUBTranslator.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView()
	:
	BView("EPUBTranslator Settings", B_WILL_DRAW)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* title = new BStringView("title",
		B_TRANSLATE("EPUB translator"));
	title->SetFont(be_bold_font);

	char version[64];
	snprintf(version, sizeof(version), "v%d.%d.%d, %s",
		(int)B_TRANSLATION_MAJOR_VERSION(EPUB_TRANSLATOR_VERSION),
		(int)B_TRANSLATION_MINOR_VERSION(EPUB_TRANSLATOR_VERSION),
		(int)B_TRANSLATION_REVISION_VERSION(EPUB_TRANSLATOR_VERSION),
		__DATE__);

	BString library(B_TRANSLATE("Based on zlib %version%"));
	library.ReplaceAll("%version%", zlibVersion());

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(new BStringView("version", version))
		.Add(new BStringView("copyright", B_UTF8_COPYRIGHT "2026 Akakor"))
		.AddGlue()
		.Add(new BStringView("library", library))
		.Add(new BStringView("library copyright",
			B_UTF8_COPYRIGHT "Jean-loup Gailly and Mark Adler"));
}
