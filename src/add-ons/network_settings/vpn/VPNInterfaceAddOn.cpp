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


static const uint32 kMsgToggleService = 'tgls';


enum VPNType {
	kTypeOpenVPN,
	kTypeWireGuard,
	kTypeIPsec,
	kTypeCount
};


struct VPNTypeInfo {
	const char* serviceName;
	const char* launcherPath;
	const char* packageLabel;
};


static const VPNTypeInfo kVPNTypes[] = {
	{ "openvpn", "/bin/openvpn_client", "openvpn" },
	{ "wireguard", "/bin/wireguard_client", "wireguard_tools" },
	{ "ipsec", "/bin/ipsec_client", "strongswan" },
};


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
								VPNInterfaceView(BNetworkSettings& settings,
									VPNType type);
	virtual						~VPNInterfaceView();

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

			bool				IsRevertable() const;
			status_t			Revert();
			void				SettingsUpdated(uint32 which);

private:
			const char*			_ServiceName() const;
			bool				_HasService() const;
			bool				_IsEnabled() const;
			bool				_IsRunning() const;
			BString				_StoredConfigPath() const;
			status_t			_Store(bool enabled, const BString& configPath);
			void				_Toggle();
			bool				_StoreWithFeedback(bool enabled,
								const BString& configPath);
			void				_UpdateEnableButton();
			bool				_RequiredBinariesExist() const;

private:
			BNetworkSettings&	fSettings;
			VPNType				fType;
			BTextControl*		fConfigControl;
			BButton*			fEnableButton;
			BString				fInitialConfigPath;
			bool				fHadService;
			bool				fWasEnabled;
};


class VPNInterfaceItem : public BNetworkSettingsItem {
public:
								VPNInterfaceItem(BNetworkSettings& settings,
									VPNType type);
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
			VPNType				fType;
			BListItem*			fItem;
			VPNInterfaceView*	fView;
};


// #pragma mark -


static BString
type_title(VPNType type)
{
	switch (type) {
		case kTypeWireGuard:
			return B_TRANSLATE("WireGuard");
		case kTypeIPsec:
			return B_TRANSLATE("IPsec");
		case kTypeOpenVPN:
		default:
			return B_TRANSLATE("OpenVPN");
	}
}


static BString
type_description(VPNType type)
{
	switch (type) {
		case kTypeIPsec:
			return B_TRANSLATE(
				"Connect this computer to an IPsec peer. Enter a readable "
				"absolute path of a swanctl configuration file containing "
				"exactly one connection; the IKE protocol, cryptography, "
				"and the tunnel are handled by the optional strongswan "
				"package, which also assigns virtual addresses and routes. "
				"The control enables or disables the service and does not "
				"prove that the tunnel is currently connected.");
		case kTypeWireGuard:
			return B_TRANSLATE(
				"Connect this computer to a WireGuard peer. Enter a readable "
				"absolute path of a wg-quick style configuration file; "
				"cryptography and the tunnel protocol are handled by the "
				"optional wireguard_tools package. Interface addresses of the "
				"configuration are assigned, but DNS settings and full-tunnel "
				"policy routing are not applied. The control enables or "
				"disables the service and does not prove that the tunnel is "
				"currently connected.");
		case kTypeOpenVPN:
		default:
			return B_TRANSLATE(
				"Connect this computer to an OpenVPN server. Enter a readable "
				"absolute OpenVPN client configuration path; cryptography and "
				"the tunnel protocol are handled by the optional openvpn "
				"package. The control enables or disables the service and "
				"does not prove that the tunnel is currently connected.");
	}
}


static BString
type_connection_label(VPNType type)
{
	switch (type) {
		case kTypeWireGuard:
			return B_TRANSLATE("WireGuard connection");
		case kTypeIPsec:
			return B_TRANSLATE("IPsec connection");
		case kTypeOpenVPN:
		default:
			return B_TRANSLATE("OpenVPN connection");
	}
}


VPNInterfaceView::VPNInterfaceView(BNetworkSettings& settings, VPNType type)
	:
	BGroupView(B_VERTICAL),
	fSettings(settings),
	fType(type),
	fHadService(false),
	fWasEnabled(false)
{
	BStringView* titleView = new BStringView("title", type_title(type));
	titleView->SetFont(be_bold_font);
	titleView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	BTextView* descriptionView = new BTextView("description");
	descriptionView->SetText(type_description(type));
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
		status_t status = fSettings.RemoveService(_ServiceName());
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


const char*
VPNInterfaceView::_ServiceName() const
{
	return kVPNTypes[fType].serviceName;
}


bool
VPNInterfaceView::_HasService() const
{
	BMessage service;
	return fSettings.GetService(_ServiceName(), service) == B_OK;
}


bool
VPNInterfaceView::_IsEnabled() const
{
	BNetworkServiceSettings service = fSettings.Service(_ServiceName());
	return service.Name() != NULL && service.IsEnabled();
}


bool
VPNInterfaceView::_IsRunning() const
{
	BNetworkServiceSettings service = fSettings.Service(_ServiceName());
	return service.Name() != NULL && service.IsEnabled() && service.IsRunning();
}


BString
VPNInterfaceView::_StoredConfigPath() const
{
	BNetworkServiceSettings service = fSettings.Service(_ServiceName());
	int32 count = service.CountArguments();
	if (count >= 2)
		return service.ArgumentAt(count - 1);
	return "";
}


status_t
VPNInterfaceView::_Store(bool enabled, const BString& configPath)
{
	BNetworkServiceSettings service;
	service.SetName(_ServiceName());
	service.SetStandAlone(true);
	service.SetEnabled(enabled);
	service.AddArgument(kVPNTypes[fType].launcherPath);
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
		"Could not save the %type connection settings: %error"));
	text.ReplaceFirst("%type", type_title(fType));
	text.ReplaceFirst("%error", strerror(status));
	BAlert* alert = new BAlert(B_TRANSLATE("Could not save settings"),
		text.String(), B_TRANSLATE("OK"));
	alert->Go();
	return false;
}


/*!	Checks that the executables the launcher for this VPN type depends on
	are installed. Both wireguard-go and wg(8) are required for WireGuard.
*/
bool
VPNInterfaceView::_RequiredBinariesExist() const
{
	switch (fType) {
		case kTypeWireGuard:
		{
			BEntry daemon("/bin/wireguard-go");
			BEntry control("/bin/wg");
			return daemon.Exists() && control.Exists();
		}
		case kTypeIPsec:
		{
			BEntry daemon("/system/lib/ipsec/charon");
			BEntry control("/bin/swanctl");
			return daemon.Exists() && control.Exists();
		}
		case kTypeOpenVPN:
		default:
		{
			BEntry binary("/bin/openvpn");
			return binary.Exists();
		}
	}
}


void
VPNInterfaceView::_Toggle()
{
	if (_IsEnabled()) {
		_StoreWithFeedback(false, _StoredConfigPath());
		return;
	}

	if (!_RequiredBinariesExist()) {
		BString text(B_TRANSLATE(
			"Install the %package package before creating a connection."));
		text.ReplaceFirst("%package", kVPNTypes[fType].packageLabel);
		BString title(B_TRANSLATE("%type is not installed"));
		title.ReplaceFirst("%type", type_title(fType));
		BAlert* alert = new BAlert(title, text, B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BString configPath = fConfigControl->Text();
	configPath.Trim();
	if (configPath.IsEmpty()) {
		BString text(B_TRANSLATE(
			"Enter the path to a %type configuration file."));
		text.ReplaceFirst("%type", type_title(fType));
		BAlert* alert = new BAlert(B_TRANSLATE("Missing configuration"),
			text, B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	if (configPath[0] != '/') {
		BString text(B_TRANSLATE(
			"The %type configuration path must start with '/'."));
		text.ReplaceFirst("%type", type_title(fType));
		BAlert* alert = new BAlert(B_TRANSLATE("Use an absolute path"),
			text, B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BEntry entry(configPath);
	if (!entry.Exists()) {
		BString text(B_TRANSLATE(
			"The selected %type configuration file does not exist."));
		text.ReplaceFirst("%type", type_title(fType));
		BAlert* alert = new BAlert(B_TRANSLATE("Configuration not found"),
			text, B_TRANSLATE("OK"));
		alert->Go();
		return;
	}

	BFile file(configPath, B_READ_ONLY);
	if (file.InitCheck() != B_OK) {
		BString text(B_TRANSLATE(
			"The selected %type configuration file cannot be read."));
		text.ReplaceFirst("%type", type_title(fType));
		BAlert* alert = new BAlert(B_TRANSLATE("Configuration is not readable"),
			text, B_TRANSLATE("OK"));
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


VPNInterfaceItem::VPNInterfaceItem(BNetworkSettings& settings, VPNType type)
	:
	fSettings(settings),
	fType(type),
	fItem(new ServiceListItem(kVPNTypes[type].serviceName,
		type_connection_label(type), settings)),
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
		fView = new VPNInterfaceView(fSettings, fType);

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
	if (cookie < (uint32)kTypeCount) {
		VPNType type = (VPNType)cookie;
		cookie++;
		return new VPNInterfaceItem(Settings(), type);
	}

	return NULL;
}


// #pragma mark -


extern "C"
BNetworkSettingsAddOn*
instantiate_network_settings_add_on(image_id image, BNetworkSettings& settings)
{
	return new VPNInterfaceAddOn(image, settings);
}
