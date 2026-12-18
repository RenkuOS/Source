/*
 * ConfigView.cpp - QOI image translator for Haiku
 *
 * Copyright (c) 2026 Johan Wagenheim <johan@dospuntos.no>
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "ConfigView.h"
#include "QOITranslator.h"
#include <Catalog.h>
#include <LayoutBuilder.h>
#include <StringView.h>
#include <cstdio>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


ConfigView::ConfigView(uint32 flags)
	:
	BView("QOITranslator Settings", flags)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BStringView* titleView = new BStringView("title", B_TRANSLATE("QOI image translator"));
	titleView->SetFont(be_bold_font);

	char version[256];
	snprintf(version, sizeof(version), B_TRANSLATE("Version %d.%d.%d, %s"),
		int(B_TRANSLATION_MAJOR_VERSION(QOI_TRANSLATOR_VERSION)),
		int(B_TRANSLATION_MINOR_VERSION(QOI_TRANSLATOR_VERSION)),
		int(B_TRANSLATION_REVISION_VERSION(QOI_TRANSLATOR_VERSION)), __DATE__);
	BStringView* versionView = new BStringView("version", version);

	BStringView* copyrightView
		= new BStringView("copyright", B_UTF8_COPYRIGHT "2026 Johan Wagenheim");
	BStringView* modificationsView
		= new BStringView("modifications", B_UTF8_COPYRIGHT "2026 Akakor");

	BStringView* libraryView = new BStringView("library",
		B_TRANSLATE("Based on qoi.h, the QOI reference codec"));
	BStringView* libraryCopyrightView = new BStringView("library copyright",
		B_UTF8_COPYRIGHT "2021 Dominic Szablewski");
	BStringView* formatView = new BStringView("format", "https://qoiformat.org/");

	// Build the layout
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(titleView)
		.Add(versionView)
		.Add(copyrightView)
		.Add(modificationsView)
		.AddGlue()
		.Add(libraryView)
		.Add(libraryCopyrightView)
		.Add(formatView);
}


ConfigView::~ConfigView()
{
}
