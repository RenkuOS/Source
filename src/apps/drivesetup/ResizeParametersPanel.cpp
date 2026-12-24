/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "ResizeParametersPanel.h"

#include <stdlib.h>

#include <Button.h>
#include <Catalog.h>
#include <Slider.h>
#include <String.h>
#include <StringView.h>
#include <TextControl.h>

#include "Support.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ResizeParametersPanel"


enum {
	MSG_SIZE_SLIDER				= 'ssld',
	MSG_SIZE_TEXTCONTROL		= 'stct'
};

static const off_t kMegaByte = 0x100000;
static const int32 kMaxSliderSteps = 0x7fffff80;


ResizeParametersPanel::ResizeParametersPanel(BWindow* window,
	BPartition* partition, off_t minSize, off_t maxSize)
	:
	AbstractParametersPanel(window),
	fPartition(partition),
	fCurrentSize(partition->Size()),
	fMinSize(minSize),
	fMaxSize(maxSize),
	fRequestedSize(partition->Size()),
	fValidatedSize(-1),
	fGranularity(kMegaByte)
{
	SetTitle(B_TRANSLATE("Resize partition"));

	_CreateControls();

	// There is no parameter editor for resizing, this type makes sure we
	// don't get one.
	Init(B_DELETE_PARAMETER_EDITOR, "", partition);

	fOkButton->SetLabel(B_TRANSLATE("Resize"));
	_Validate();
}


ResizeParametersPanel::~ResizeParametersPanel()
{
}


status_t
ResizeParametersPanel::Go(off_t& size)
{
	// The object will be deleted in Go(), so we need to get the values via
	// a BMessage
	BMessage storage;
	BString parameters;
	status_t status = AbstractParametersPanel::Go(parameters, storage);
	if (status != B_OK)
		return status;

	size = storage.GetInt64("size", -1);
	return size >= 0 ? B_OK : B_BAD_VALUE;
}


void
ResizeParametersPanel::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case MSG_SIZE_SLIDER:
			fRequestedSize = _SliderSize();
			_UpdateSizeTextControl();
			_Validate();
			break;

		case MSG_SIZE_TEXTCONTROL:
		{
			off_t size = strtoll(fSizeTextControl->Text(), NULL, 10)
				* kMegaByte;
			fRequestedSize = size;
			if (size >= fMinSize && size <= fMaxSize)
				_SetSliderSize(size);
			_Validate();
			break;
		}

		default:
			AbstractParametersPanel::MessageReceived(message);
	}
}


bool
ResizeParametersPanel::NeedsEditor() const
{
	return false;
}


status_t
ResizeParametersPanel::ParametersReceived(const BString& parameters,
	BMessage& storage)
{
	if (fValidatedSize < 0)
		return B_BAD_VALUE;

	return storage.SetInt64("size", fValidatedSize);
}


void
ResizeParametersPanel::AddControls(BLayoutBuilder::Group<>& builder,
	BView* editorView)
{
	builder
		.AddGrid(B_USE_DEFAULT_SPACING, B_USE_SMALL_SPACING)
			.Add(new BStringView("current label",
				B_TRANSLATE("Current size:")), 0, 0)
			.Add(fCurrentSizeView, 1, 0)
			.Add(new BStringView("min label",
				B_TRANSLATE("Minimum size:")), 0, 1)
			.Add(fMinSizeView, 1, 1)
			.Add(new BStringView("max label",
				B_TRANSLATE("Maximum size:")), 0, 2)
			.Add(fMaxSizeView, 1, 2)
		.End()
		.Add(fSizeSlider)
		.Add(fSizeTextControl)
		.Add(fResultView);
}


void
ResizeParametersPanel::_CreateControls()
{
	char buffer[64];

	fCurrentSizeView = new BStringView("current size",
		string_for_size(fCurrentSize, buffer, sizeof(buffer)));
	fMinSizeView = new BStringView("min size",
		string_for_size(fMinSize, buffer, sizeof(buffer)));
	fMaxSizeView = new BStringView("max size",
		string_for_size(fMaxSize, buffer, sizeof(buffer)));

	// Use a power of two granularity that keeps the number of slider steps
	// in range
	off_t range = fMaxSize - fMinSize;
	while (range / fGranularity > kMaxSliderSteps)
		fGranularity *= 2;
	int32 steps = int32(range / fGranularity);
	if (steps == 0 && range > 0)
		steps = 1;

	fSizeSlider = new BSlider("size slider", B_TRANSLATE("New size"), NULL, 0,
		steps, B_HORIZONTAL, B_TRIANGLE_THUMB);
	rgb_color fillColor = ui_color(B_CONTROL_HIGHLIGHT_COLOR);
	fSizeSlider->UseFillColor(true, &fillColor);
	fSizeSlider->SetModificationMessage(new BMessage(MSG_SIZE_SLIDER));
	fSizeSlider->SetEnabled(steps > 0);
	// An arrow key moves the size by 1% of the range, like in Create
	fSizeSlider->SetKeyIncrementValue(steps >= 100 ? steps / 100 : 1);

	char minString[64];
	char maxString[64];
	fSizeSlider->SetLimitLabels(
		string_for_size(fMinSize, minString, sizeof(minString)),
		string_for_size(fMaxSize, maxString, sizeof(maxString)));
	_SetSliderSize(fCurrentSize);

	fSizeTextControl = new BTextControl("size control",
		B_TRANSLATE("New size in MiB:"), "", NULL);
	for (int32 i = 0; i < 256; i++)
		fSizeTextControl->TextView()->DisallowChar(i);
	for (int32 i = '0'; i <= '9'; i++)
		fSizeTextControl->TextView()->AllowChar(i);
	_UpdateSizeTextControl();
	fSizeTextControl->SetModificationMessage(
		new BMessage(MSG_SIZE_TEXTCONTROL));
	fInitialFocus = fSizeTextControl;

	fResultView = new BStringView("result", "");
}


off_t
ResizeParametersPanel::_SliderSize() const
{
	int32 minValue;
	int32 maxValue;
	fSizeSlider->GetLimits(&minValue, &maxValue);

	int32 value = fSizeSlider->Value();
	if (value >= maxValue)
		return fMaxSize;

	return fMinSize + value * fGranularity;
}


void
ResizeParametersPanel::_SetSliderSize(off_t size)
{
	fSizeSlider->SetValue(int32((size - fMinSize + fGranularity / 2)
		/ fGranularity));
}


void
ResizeParametersPanel::_UpdateSizeTextControl()
{
	BString sizeString;
	sizeString << fRequestedSize / kMegaByte;
	fSizeTextControl->SetText(sizeString.String());
}


void
ResizeParametersPanel::_Validate()
{
	// Ask the partitioning and file systems which size they would actually
	// use for the requested one
	off_t size = fRequestedSize;
	status_t status = B_BAD_VALUE;
	if (size >= fMinSize && size <= fMaxSize)
		status = fPartition->ValidateResize(&size);
	if (status == B_OK && (size < fMinSize || size > fMaxSize))
		status = B_BAD_VALUE;

	if (status != B_OK) {
		fValidatedSize = -1;
		fResultView->SetText(B_TRANSLATE("The partition cannot be resized "
			"to this size."));
		fOkButton->SetEnabled(false);
		return;
	}

	fValidatedSize = size;

	char buffer[64];
	BString text;
	if (size == fCurrentSize)
		text = B_TRANSLATE("The size does not change.");
	else {
		text = B_TRANSLATE("The partition will be resized to %size%.");
		text.ReplaceFirst("%size%",
			string_for_size(size, buffer, sizeof(buffer)));
	}
	fResultView->SetText(text.String());
	fOkButton->SetEnabled(size != fCurrentSize);
}
