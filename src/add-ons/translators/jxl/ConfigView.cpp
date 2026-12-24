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
#include <String.h>
#include <StringView.h>

#include <stdio.h>

#include <jxl/decode.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView(uint32 flags)
	:
	BView("JXLTranslator Settings", flags)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* title = new BStringView("title",
		B_TRANSLATE("JPEG XL image translator"));
	title->SetFont(be_bold_font);

	char versionString[256];
	snprintf(versionString, sizeof(versionString), "v%d.%d.%d, %s",
		static_cast<int>(B_TRANSLATION_MAJOR_VERSION(JXL_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_MINOR_VERSION(JXL_TRANSLATOR_VERSION)),
		static_cast<int>(B_TRANSLATION_REVISION_VERSION(
			JXL_TRANSLATOR_VERSION)),
		__DATE__);
	BStringView* version = new BStringView("version", versionString);
	BStringView* copyright = new BStringView("copyright",
		B_UTF8_COPYRIGHT "2026 Akakor");

	// the version of the libjxl that is loaded, as major * 1000000 +
	// minor * 1000 + patch
	uint32 jxlVersion = JxlDecoderVersion();
	BString libraryVersion;
	libraryVersion.SetToFormat("%u.%u.%u", (unsigned)(jxlVersion / 1000000),
		(unsigned)(jxlVersion / 1000 % 1000), (unsigned)(jxlVersion % 1000));
	BString libraryInfo = B_TRANSLATE("Based on libjxl %version%");
	libraryInfo.ReplaceAll("%version%", libraryVersion);
	BStringView* library = new BStringView("library", libraryInfo.String());
	BStringView* libraryCopyright = new BStringView("library copyright",
		B_UTF8_COPYRIGHT "the JPEG XL Project Authors");

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(version)
		.Add(copyright)
		.AddGlue()
		.Add(library)
		.Add(libraryCopyright);
}


ConfigView::~ConfigView()
{
}
