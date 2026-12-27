/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.cpp
 */

#include "ConfigView.h"

#include <Catalog.h>
#include <CheckBox.h>
#include <LayoutBuilder.h>
#include <Slider.h>
#include <StringView.h>
#include <Window.h>

#include <stdio.h>

#include "HEICTranslator.h"
#include "TranslatorSettings.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ConfigView"


static const uint32 kMsgQuality = 'qlty';
static const uint32 kMsgAllCores = 'cpus';


ConfigView::ConfigView(TranslatorSettings* settings)
	:
	BGroupView("HEICTranslator Settings", B_VERTICAL),
	fSettings(settings)
{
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
	BStringView* encoder = new BStringView("encoder",
		B_TRANSLATE("and on the HEVC encoder of gen2brain/h265"));
	BStringView* encoderCopyright = new BStringView("encoder copyright",
		B_UTF8_COPYRIGHT "2025 roticv");
	BStringView* encoderCopyright2 = new BStringView("encoder copyright 2",
		B_UTF8_COPYRIGHT "2026 Karpeles Lab Inc.");

	fQualitySlider = new BSlider("quality", B_TRANSLATE("Output quality:"),
		new BMessage(kMsgQuality), 1, 100, B_HORIZONTAL, B_TRIANGLE_THUMB);
	fQualitySlider->SetHashMarks(B_HASH_MARKS_BOTTOM);
	fQualitySlider->SetHashMarkCount(10);
	fQualitySlider->SetLimitLabels(B_TRANSLATE("Low"), B_TRANSLATE("High"));
	fQualitySlider->SetValue(fSettings->SetGetInt32(HEIC_SETTING_QUALITY));

	fAllCoresCheckBox = new BCheckBox("all cores",
		B_TRANSLATE("Use all processor cores (files slightly larger)"),
		new BMessage(kMsgAllCores));
	if (fSettings->SetGetBool(HEIC_SETTING_ALL_CORES))
		fAllCoresCheckBox->SetValue(B_CONTROL_ON);

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.SetInsets(B_USE_DEFAULT_SPACING)
		.Add(title)
		.Add(version)
		.Add(copyright)
		.AddGlue()
		.Add(fQualitySlider)
		.Add(fAllCoresCheckBox)
		.AddGlue()
		.Add(decoder)
		.Add(decoderCopyright)
		.Add(decoderCopyright2)
		.Add(encoder)
		.Add(encoderCopyright)
		.Add(encoderCopyright2);
}


ConfigView::~ConfigView()
{
	fSettings->Release();
}


void
ConfigView::AttachedToWindow()
{
	BGroupView::AttachedToWindow();
	fQualitySlider->SetTarget(this);
	fAllCoresCheckBox->SetTarget(this);
	if (Parent() == NULL && Window()->GetLayout() == NULL) {
		Window()->SetLayout(new BGroupLayout(B_VERTICAL));
		Window()->ResizeTo(PreferredSize().Width(), PreferredSize().Height());
	}
}


void
ConfigView::MessageReceived(BMessage* message)
{
	int32 value;
	if (message->what == kMsgQuality
		&& (message->FindInt32("be:value", &value) == B_OK
			|| message->FindInt32("value", &value) == B_OK)) {
		fSettings->SetGetInt32(HEIC_SETTING_QUALITY, &value);
		fSettings->SaveSettings();
		return;
	}
	if (message->what == kMsgAllCores) {
		bool allCores = fAllCoresCheckBox->Value() == B_CONTROL_ON;
		fSettings->SetGetBool(HEIC_SETTING_ALL_CORES, &allCores);
		fSettings->SaveSettings();
		return;
	}
	BGroupView::MessageReceived(message);
}
