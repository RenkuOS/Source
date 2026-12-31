/*
 * Copyright 2015 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, <axeld@pinc-software.de>
 */


#include "ServiceView.h"

#include <string.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <LayoutBuilder.h>
#include <StringView.h>
#include <TextView.h>


static const uint32 kMsgToggleService = 'tgls';


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ServiceView"


ServiceView::ServiceView(const char* name, const char* executable,
	const char* title, const char* description, BNetworkSettings& settings)
	:
	BGroupView(B_VERTICAL),
	fName(name),
	fExecutable(executable),
	fSettings(settings)
{
	BStringView* titleView = new BStringView("service", title);
	titleView->SetFont(be_bold_font);
	titleView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	BTextView* descriptionView = new BTextView("description");
	descriptionView->SetText(description);
	descriptionView->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	descriptionView->MakeEditable(false);

	fEnableButton = new BButton("toggler", B_TRANSLATE("Enable"),
		new BMessage(kMsgToggleService));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.Add(titleView)
		.Add(descriptionView)
		.AddGlue()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(fEnableButton);

	SetExplicitMinSize(BSize(200, B_SIZE_UNSET));
	_UpdateEnableButton();

	fWasEnabled = IsEnabled();
}


ServiceView::~ServiceView()
{
}


bool
ServiceView::IsRevertable() const
{
	return IsEnabled() != fWasEnabled;
}


status_t
ServiceView::Revert()
{
	if (IsRevertable())
		return _Toggle();

	return B_OK;
}


void
ServiceView::SettingsUpdated(uint32 which)
{
	if (which == BNetworkSettings::kMsgServiceSettingsUpdated)
		_UpdateEnableButton();
}


void
ServiceView::AttachedToWindow()
{
	fEnableButton->SetTarget(this);
}


void
ServiceView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgToggleService:
			_Toggle();
			break;

		default:
			BView::MessageReceived(message);
			break;
	}
}


/*!	Returns whether the service is enabled in the settings. The net_server
	only starts or stops it some time after they have been changed.
*/
bool
ServiceView::IsEnabled() const
{
	return fSettings.Service(fName).IsEnabled();
}


/*!	Enables the service with the settings it already has, or with the default
	ones, if there are none that could be used.
*/
status_t
ServiceView::Enable()
{
	BMessage service;
	if (fSettings.GetService(fName, service) == B_OK) {
		service.RemoveName("disabled");
		if (BNetworkServiceSettings(service).InitCheck() == B_OK)
			return fSettings.AddService(service);
	}

	BNetworkServiceSettings settings;
	settings.SetName(fName);
	GetDefaults(settings);

	service.MakeEmpty();
	status_t status = settings.GetMessage(service);
	if (status != B_OK)
		return status;

	return fSettings.AddService(service);
}


/*!	Only marks the service as disabled, so that its other settings are still
	there when it is enabled again.
*/
status_t
ServiceView::Disable()
{
	BMessage service;
	status_t status = fSettings.GetService(fName, service);
	if (status == B_OK)
		status = service.SetBool("disabled", true);
	if (status != B_OK)
		return status;

	return fSettings.AddService(service);
}


void
ServiceView::GetDefaults(BNetworkServiceSettings& settings) const
{
	settings.AddArgument(fExecutable);
}


status_t
ServiceView::_Toggle()
{
	BMessage previous;
	bool hadSettings = fSettings.GetService(fName, previous) == B_OK;

	status_t status = IsEnabled() ? Disable() : Enable();
	if (status != B_OK) {
		// Don't pretend that the change has been made
		if (hadSettings)
			fSettings.AddService(previous);
		else
			fSettings.RemoveService(fName);

		BString text;
		text.SetToFormat(
			B_TRANSLATE("Could not change the service settings: %s"),
			strerror(status));
		BAlert* alert = new BAlert(B_TRANSLATE("Service settings error"),
			text.String(), B_TRANSLATE("OK"));
		alert->Go(NULL);
	}

	_UpdateEnableButton();
	return status;
}


void
ServiceView::_UpdateEnableButton()
{
	fEnableButton->SetLabel(IsEnabled()
		? B_TRANSLATE("Disable") : B_TRANSLATE("Enable"));
}
