/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "ConfigView.h"

#include <Catalog.h>
#include <LayoutBuilder.h>
#include <Spinner.h>
#include <StringView.h>
#include <Window.h>

#include <stdio.h>

#include "PDFTranslator.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


static const uint32 kMsgDpi = 'dpi ';


ConfigView::ConfigView(TranslatorSettings* settings)
	:
	BGroupView("PDFTranslator Settings", B_VERTICAL),
	fSettings(settings)
{
	BStringView* title = new BStringView("title",
		B_TRANSLATE("PDF document translator"));
	title->SetFont(be_bold_font);

	char versionString[256];
	snprintf(versionString, sizeof(versionString), "v%d.%d.%d, %s",
		(int)B_TRANSLATION_MAJOR_VERSION(PDF_TRANSLATOR_VERSION),
		(int)B_TRANSLATION_MINOR_VERSION(PDF_TRANSLATOR_VERSION),
		(int)B_TRANSLATION_REVISION_VERSION(PDF_TRANSLATOR_VERSION), __DATE__);

	fDpiSpinner = new BSpinner("dpi", B_TRANSLATE("Resolution (dpi):"),
		new BMessage(kMsgDpi));
	fDpiSpinner->SetRange(PDF_MIN_DPI, PDF_MAX_DPI);
	fDpiSpinner->SetValue(fSettings->SetGetInt32(PDF_SETTING_DPI));

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(new BStringView("version", versionString))
		.Add(new BStringView("copyright", B_UTF8_COPYRIGHT "2026 Akakor"))
		.AddGlue()
		.Add(fDpiSpinner)
		.AddGlue()
		.Add(new BStringView("library", B_TRANSLATE("Based on PDFium")))
		.Add(new BStringView("library copyright",
			B_UTF8_COPYRIGHT "2014 The PDFium Authors"));
}


ConfigView::~ConfigView()
{
	fSettings->Release();
}


void
ConfigView::AttachedToWindow()
{
	BGroupView::AttachedToWindow();
	fDpiSpinner->SetTarget(this);
	if (Parent() == NULL && Window()->GetLayout() == NULL) {
		Window()->SetLayout(new BGroupLayout(B_VERTICAL));
		Window()->ResizeTo(PreferredSize().Width(), PreferredSize().Height());
	}
}


void
ConfigView::MessageReceived(BMessage* message)
{
	if (message->what == kMsgDpi) {
		int32 dpi = fDpiSpinner->Value();
		fSettings->SetGetInt32(PDF_SETTING_DPI, &dpi);
		fSettings->SaveSettings();
		return;
	}
	BGroupView::MessageReceived(message);
}
