/*
 * Copyright 2015-2017 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, <axeld@pinc-software.de>
 *		Ingo Weinhold <ingo_weinhold@gmx.de>
 *		Alexander von Gluck IV <kallisti5@unixzen.com>
 */


#include <string.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <Entry.h>
#include <File.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <NetworkSettings.h>
#include <NetworkSettingsAddOn.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>

#include "ServiceListItem.h"


using namespace BNetworkKit;


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "VPNInterfaceAddOn"


static const char* kOpenVPNServiceName = "openvpn";
static const char* kOpenVPNLauncher = "/bin/openvpn_client";
static const uint32 kMsgToggleService = 'tgls';


class VPNInterfaceAddOn : public BNetworkSettingsAddOn {
public:
								VPNInterfaceAddOn(image_id image,
									BNetworkSettings& settings);
	virtual						~VPNInterfaceAddOn();

	virtual	BNetworkSettingsItem*
								CreateNextItem(uint32& cookie);
};


class VPNInterfaceView : public BGroupView {
public:
								VPNInterfaceView(BNetworkSettings& settings);
	virtual						~VPNInterfaceView();

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

			bool				IsRevertable() const;
			status_t			Revert();
			void				SettingsUpdated(uint32 which);

private:
			bool				_HasService() const;
			bool				_IsEnabled() const;
			bool				_IsRunning() const;
			BString				_StoredConfigPath() const;
			status_t			_Store(bool enabled, const BString& configPath);
			void				_Toggle();
			bool				_StoreWithFeedback(bool enabled,
								const BString& configPath);
			void				_UpdateEnableButton();

private:
			BNetworkSettings&	fSettings;
			BTextControl*		fConfigControl;
			BButton*			fEnableButton;
			BString				fInitialConfigPath;
			bool				fHadService;
			bool				fWasEnabled;
};


class VPNInterfaceItem : public BNetworkSettingsItem {
public:
								VPNInterfaceItem(BNetworkSettings& settings);
	virtual						~VPNInterfaceItem();

	virtual	BNetworkSettingsType
								Type() const;

	virtual BListItem*			ListItem();
	virtual BView*				View();

	virtual status_t			Revert();
	virtual bool				IsRevertable();
	virtual void				SettingsUpdated(uint32 which);

private:
			BNetworkSettings&	fSettings;
			BListItem*			fItem;
			VPNInterfaceView*	fView;
};


// #pragma mark -


VPNInterfaceView::VPNInterfaceView(BNetworkSettings& settings)
	:
	BGroupView(B_VERTICAL),
	fSettings(settings),
	fHadService(false),
	fWasEnabled(false)
{
	BStringView* titleView = new BStringView("title", B_TRANSLATE("OpenVPN"));
	titleView->SetFont(be_bold_font);
	titleView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	BTextView* descriptionView = new BTextView("description");
	descriptionView->SetText(B_TRANSLATE(
		"Connect this computer to an OpenVPN server. Enter a readable "
		"absolute OpenVPN client configuration path; cryptography and the tunnel "
		"protocol are handled by the optional openvpn package. The control "
		"enables or disables the service and does not prove that the tunnel is "
		"currently connected."));
	descriptionView->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	descriptionView->MakeEditable(false);

	fConfigControl = new BTextControl("config",
		B_TRANSLATE("Configuration file:"), "", NULL);
	fConfigControl->SetText(_StoredConfigPath());
	fInitialConfigPath = fConfigControl->Text();

	fEnableButton = new BButton("toggler", B_TRANSLATE("Connect"),
		new BMessage(kMsgToggleService));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.Add(titleView)
		.Add(descriptionView)
		.Add(fConfigControl)
		.AddGlue()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(fEnableButton);

	SetExplicitMinSize(BSize(200, B_SIZE_UNSET));
	fHadService = _HasService();
	fWasEnabled = _IsEnabled();
	_UpdateEnableButton();
}


VPNInterfaceView::~VPNInterfaceView()
{
}


void
VPNInterfaceView::AttachedToWindow()
{
	fEnableButton->SetTarget(this);
}


void
VPNInterfaceView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgToggleService:
			_Toggle();
			break;

		default:
			BGroupView::MessageReceived(message);
			break;
	}
}


bool
VPNInterfaceView::IsRevertable() const
{
	return _IsEnabled() != fWasEnabled
		|| BString(fConfigControl->Text()) != fInitialConfigPath;
}


status_t
VPNInterfaceView::Revert()
{
	if (!IsRevertable())
		return B_OK;

	fConfigControl->SetText(fInitialConfigPath);
	if (!fHadService) {
		status_t status = fSettings.RemoveService(kOpenVPNServiceName);
		return status == B_ENTRY_NOT_FOUND ? B_OK : status;
	}
	return _Store(fWasEnabled, fInitialConfigPath);
}


void
VPNInterfaceView::SettingsUpdated(uint32 which)
{
	if (which == BNetworkSettings::kMsgServiceSettingsUpdated)
		_UpdateEnableButton();
}


bool
VPNInterfaceView::_HasService() const
{
	BMessage service;
	return fSettings.GetService(kOpenVPNServiceName, service) == B_OK;
}


bool
VPNInterfaceView::_IsEnabled() const
{
	BNetworkServiceSettings service = fSettings.Service(kOpenVPNServiceName);
	return service.Name() != NULL && service.IsEnabled();
}


bool
VPNInterfaceView::_IsRunning() const
{
	BNetworkServiceSettings service = fSettings.Service(kOpenVPNServiceName);
	return service.Name() != NULL && service.IsEnabled() && service.IsRunning();
}


BString
VPNInterfaceView::_StoredConfigPath() const
{
	BNetworkServiceSettings service = fSettings.Service(kOpenVPNServiceName);
	int32 count = service.CountArguments();
	if (count >= 2)
		return service.ArgumentAt(count - 1);
	return "";
}


status_t
VPNInterfaceView::_Store(bool enabled, const BString& configPath)
{
	BNetworkServiceSettings service;
	service.SetName(kOpenVPNServiceName);
	service.SetStandAlone(true);
	service.SetEnabled(enabled);
	service.AddArgument(kOpenVPNLauncher);
	service.AddArgument(configPath.String());

	BMessage message;
	status_t status = service.GetMessage(message);
	if (status == B_OK)
		status = fSettings.AddService(message);
	return status;
}


bool
VPNInterfaceView::_StoreWithFeedback(bool enabled, const BString& configPath)
{
	status_t status = _Store(enabled, configPath);
	if (status == B_OK) {
		_UpdateEnableButton();
		return true;
	}

	BString text(B_TRANSLATE(
		"Could not save the OpenVPN connection settings: %error"));
	text.ReplaceFirst("%error", strerror(status));
	BAlert* alert = new BAlert(B_TRANSLATE("Could not save settings"), text.String(),
		B_TRANSLATE("OK"));
	alert->Go();
	return false;
}


void
VPNInterfaceView::_Toggle()
{
	if (_IsEnabled()) {
		_StoreWithFeedback(false, _StoredConfigPath());
		return;
	}

	BEntry openvpn("/bin/openvpn");
	if (!openvpn.Exists()) {
		BAlert* alert = new BAlert(B_TRANSLATE("OpenVPN is not installed"),
			B_TRANSLATE("Install the openvpn package before creating a connection."),
			B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BString configPath = fConfigControl->Text();
	configPath.Trim();
	if (configPath.IsEmpty()) {
		BAlert* alert = new BAlert(B_TRANSLATE("Missing configuration"),
			B_TRANSLATE("Enter the path to an OpenVPN configuration file."),
			B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	if (configPath[0] != '/') {
		BAlert* alert = new BAlert(B_TRANSLATE("Use an absolute path"),
			B_TRANSLATE("The OpenVPN configuration path must start with '/'."),
			B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BEntry entry(configPath);
	if (!entry.Exists()) {
		BAlert* alert = new BAlert(B_TRANSLATE("Configuration not found"),
			B_TRANSLATE("The selected OpenVPN configuration file does not exist."),
			B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BFile file(configPath, B_READ_ONLY);
	if (file.InitCheck() != B_OK) {
		BAlert* alert = new BAlert(B_TRANSLATE("Configuration is not readable"),
			B_TRANSLATE("The selected OpenVPN configuration file cannot be read."),
			B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	_StoreWithFeedback(true, configPath);
}


void
VPNInterfaceView::_UpdateEnableButton()
{
	fEnableButton->SetLabel(_IsEnabled()
		? B_TRANSLATE("Disconnect") : B_TRANSLATE("Connect"));
}


// #pragma mark -


VPNInterfaceItem::VPNInterfaceItem(BNetworkSettings& settings)
	:
	fSettings(settings),
	fItem(new ServiceListItem(kOpenVPNServiceName,
		B_TRANSLATE("OpenVPN connection"), settings)),
	fView(NULL)
{
}


VPNInterfaceItem::~VPNInterfaceItem()
{
	if (fView != NULL && fView->Parent() == NULL)
		delete fView;

	delete fItem;
}


BNetworkSettingsType
VPNInterfaceItem::Type() const
{
	return B_NETWORK_SETTINGS_TYPE_VPN;
}


BListItem*
VPNInterfaceItem::ListItem()
{
	return fItem;
}


BView*
VPNInterfaceItem::View()
{
	if (fView == NULL)
		fView = new VPNInterfaceView(fSettings);

	return fView;
}


status_t
VPNInterfaceItem::Revert()
{
	return fView != NULL ? fView->Revert() : B_OK;
}


bool
VPNInterfaceItem::IsRevertable()
{
	return fView != NULL ? fView->IsRevertable() : false;
}


void
VPNInterfaceItem::SettingsUpdated(uint32 which)
{
	if (fView != NULL)
		fView->SettingsUpdated(which);
	BNetworkSettingsItem::SettingsUpdated(which);
}


// #pragma mark -


VPNInterfaceAddOn::VPNInterfaceAddOn(image_id image,
	BNetworkSettings& settings)
	:
	BNetworkSettingsAddOn(image, settings)
{
}


VPNInterfaceAddOn::~VPNInterfaceAddOn()
{
}


BNetworkSettingsItem*
VPNInterfaceAddOn::CreateNextItem(uint32& cookie)
{
	if (cookie++ == 0)
		return new VPNInterfaceItem(Settings());

	return NULL;
}


// #pragma mark -


extern "C"
BNetworkSettingsAddOn*
instantiate_network_settings_add_on(image_id image, BNetworkSettings& settings)
{
	return new VPNInterfaceAddOn(image, settings);
}
