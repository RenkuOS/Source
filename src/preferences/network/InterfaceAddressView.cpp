/*
 * Copyright 2004-2015 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Alexander von Gluck, kallisti5@unixzen.com
 *		John Scipione, jscipione@gmail.com
 */


#include "InterfaceAddressView.h"

#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <net/if.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <Screen.h>
#include <Size.h>
#include <StringView.h>
#include <TextControl.h>

#include "IPAddressControl.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "IntefaceAddressView"


const uint32 kModeAuto = 'iato';
const uint32 kModeStatic = 'istc';
const uint32 kModeDisabled = 'ioff';
const uint32 kMsgApply = 'aply';


static bool
valid_address_text(int family, const char* text, BNetworkAddress* result)
{
	BString string(text);
	string.Trim();
	if (string.IsEmpty())
		return false;

	BNetworkAddress address;
	if (!IPAddressControl::IsValidAddress(family, string.String())
		|| address.SetTo(family, string.String(), (char*)NULL,
			B_NO_ADDRESS_RESOLUTION) != B_OK || address.IsEmpty())
		return false;

	if (result != NULL)
		*result = address;
	return true;
}


static bool
valid_ipv4_netmask(const BNetworkAddress& mask)
{
	if (mask.Family() != AF_INET)
		return false;

	const sockaddr_in& in = (const sockaddr_in&)mask.SockAddr();
	uint32 inverse = ~ntohl(in.sin_addr.s_addr);
	return (inverse & (inverse + 1)) == 0;
}


static bool
valid_ipv6_netmask(const BNetworkAddress& mask)
{
	if (mask.Family() != AF_INET6)
		return false;

	const sockaddr_in6& in6 = (const sockaddr_in6&)mask.SockAddr();
	bool zero = false;
	for (int i = 0; i < 16; i++) {
		uint8 byte = in6.sin6_addr.s6_addr[i];
		for (int bit = 7; bit >= 0; bit--) {
			bool one = (byte & (1 << bit)) != 0;
			if (one && zero)
				return false;
			if (!one)
				zero = true;
		}
	}
	return true;
}


static bool
same_address(const BNetworkInterfaceAddressSettings& a,
	const BNetworkInterfaceAddressSettings& b)
{
	BMessage messageA;
	BMessage messageB;
	return a.GetMessage(messageA) == B_OK && b.GetMessage(messageB) == B_OK
		&& messageA.HasSameData(messageB);
}


// #pragma mark - InterfaceAddressView


InterfaceAddressView::InterfaceAddressView(int family,
	const char* interface, BNetworkSettings& settings)
	:
	BGroupView(B_VERTICAL),
	fFamily(family),
	fInterface(interface),
	fSettings(settings)
{
	SetLayout(new BGroupLayout(B_VERTICAL));

	// Create our controls
	fModePopUpMenu = new BPopUpMenu("modes");

	if (fFamily == AF_INET) {
		fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("DHCP"),
			new BMessage(kModeAuto)));
	}

	if (fFamily == AF_INET6) {
		// Automatic can be DHCPv6 or Router Advertisements
		fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("Automatic"),
			new BMessage(kModeAuto)));
	}

	fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("Static"),
		new BMessage(kModeStatic)));
	fModePopUpMenu->AddSeparatorItem();
	fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("Disabled"),
		new BMessage(kModeDisabled)));

	fModeField = new BMenuField(B_TRANSLATE("Mode:"), fModePopUpMenu);
	fModeField->SetToolTip(
		B_TRANSLATE("The method for obtaining an IP address"));

	float minimumWidth = be_control_look->DefaultItemSpacing() * 15;

	fAddressField = new IPAddressControl(fFamily, B_TRANSLATE("IP address:"),
		NULL);
	fAddressField->SetToolTip(B_TRANSLATE("Your IP address"));
	fAddressField->TextView()->SetExplicitMinSize(
		BSize(minimumWidth, B_SIZE_UNSET));
	fAddressField->SetAllowEmpty(false);
	fNetmaskField = new IPAddressControl(fFamily, B_TRANSLATE("Netmask:"),
		NULL);
	fNetmaskField->SetToolTip(B_TRANSLATE(
		"The netmask defines your local network"));
	fNetmaskField->TextView()->SetExplicitMinSize(
		BSize(minimumWidth, B_SIZE_UNSET));
	fNetmaskField->SetAllowEmpty(false);
	fGatewayField = new IPAddressControl(fFamily, B_TRANSLATE("Gateway:"),
		NULL);
	fGatewayField->SetToolTip(B_TRANSLATE("Your gateway to the internet"));
	fGatewayField->TextView()->SetExplicitMinSize(
		BSize(minimumWidth, B_SIZE_UNSET));

	fApplyButton = new BButton("apply", B_TRANSLATE("Apply"),
		new BMessage(kMsgApply));

	fOriginalAddress = _SavedAddress();
	_UpdateFields();

	BLayoutBuilder::Group<>(this)
		.AddGrid()
			.AddMenuField(fModeField, 0, 0, B_ALIGN_RIGHT)
			.AddTextControl(fAddressField, 0, 1, B_ALIGN_RIGHT)
			.AddTextControl(fNetmaskField, 0, 2, B_ALIGN_RIGHT)
			.AddTextControl(fGatewayField, 0, 3, B_ALIGN_RIGHT)
		.End()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(fApplyButton)
		.End()
		.AddGlue();
}


InterfaceAddressView::~InterfaceAddressView()
{
}


// #pragma mark - InterfaceAddressView virtual methods


void
InterfaceAddressView::AttachedToWindow()
{
	fModePopUpMenu->SetTargetForItems(this);
	fApplyButton->SetTarget(this);
}


void
InterfaceAddressView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kModeAuto:
		case kModeStatic:
		case kModeDisabled:
			if (message->what == fLastMode)
				break;

			_SetModeField(message->what);
			if (message->what == kModeStatic)
				fAddressField->MakeFocus(true);
			else
				_UpdateSettings();
			break;

		case kMsgApply:
			_UpdateSettings();
			break;

		default:
			BView::MessageReceived(message);
	}
}


// #pragma mark - InterfaceAddressView public methods


/*!	Only restores the address of this family, as the rest of the interface
	settings may have been changed elsewhere.
*/
status_t
InterfaceAddressView::Revert()
{
	status_t status = B_OK;
	if (IsRevertable())
		status = _SaveAddress(fOriginalAddress);

	// Give up what has been entered, but not saved
	_UpdateFields();
	return status;
}


bool
InterfaceAddressView::IsRevertable() const
{
	return !same_address(_SavedAddress(), fOriginalAddress);
}


void
InterfaceAddressView::ConfigurationUpdated(const BMessage& message)
{
	const char* interface = message.GetString("interface", NULL);
	if (interface == NULL || strcmp(interface, fInterface.Name()) != 0)
		return;

	if (!_HasUnsavedEdits())
		_UpdateFields();
}


// #pragma mark - InterfaceAddressView private methods


void
InterfaceAddressView::_EnableFields(bool enable)
{
	fAddressField->SetEnabled(enable);
	fNetmaskField->SetEnabled(enable);
	fGatewayField->SetEnabled(enable);
	fApplyButton->SetEnabled(enable);
}


/*!	Updates the UI to match the current interface configuration.

	The interface settings may be consulted to determine if the
	automatic configuration has been specified, if there was no
	configuration yet.
*/
void
InterfaceAddressView::_UpdateFields()
{
	BMessage interfaceSettings;
	fSettings.GetInterface(fInterface.Name(), interfaceSettings);

	bool autoConfigure = interfaceSettings.IsEmpty();
	if (!autoConfigure) {
		BNetworkInterfaceSettings settings(interfaceSettings);
		autoConfigure = settings.IsAutoConfigure(fFamily);
	}

	BNetworkInterfaceAddress address;
	status_t status = B_ERROR;

	int32 index = fInterface.FindFirstAddress(fFamily);
	if (index >= 0)
		status = fInterface.GetAddressAt(index, address);
	if (!autoConfigure && (index < 0 || status != B_OK
			|| address.Address().IsEmpty())) {
		_SetModeField(kModeDisabled);
		_RememberFields();
		return;
	}

	if (autoConfigure)
		_SetModeField(kModeAuto);
	else
		_SetModeField(kModeStatic);

	fAddressField->SetText(address.Address().ToString());
	fNetmaskField->SetText(address.Mask().ToString());

	BNetworkAddress gateway;
	if (fInterface.GetDefaultGateway(fFamily, gateway) == B_OK)
		fGatewayField->SetText(gateway.ToString());
	else {
		// Taking the interface down removes its default route, but the
		// saved configuration may still have a static gateway.
		BNetworkInterfaceSettings settings(interfaceSettings);
		int32 savedIndex = settings.FindFirstAddress(fFamily);
		if (savedIndex >= 0
			&& !settings.AddressAt(savedIndex).Gateway().IsEmpty()) {
			fGatewayField->SetText(
				settings.AddressAt(savedIndex).Gateway().ToString());
		} else
			fGatewayField->SetText(NULL);
	}

	_RememberFields();
}


void
InterfaceAddressView::_SetModeField(uint32 mode)
{
	BMenuItem* item = fModePopUpMenu->FindItem(mode);
	if (item != NULL)
		item->SetMarked(true);

	_EnableFields(mode == kModeStatic);

	if (mode == kModeDisabled) {
		fAddressField->SetText(NULL);
		fNetmaskField->SetText(NULL);
		fGatewayField->SetText(NULL);
	}

	fLastMode = mode;
}


/*!	Returns whether the user has entered something that hasn't been saved yet.
	This is only possible in static mode, as the other modes are saved at once.
*/
bool
InterfaceAddressView::_HasUnsavedEdits() const
{
	return fLastMode == kModeStatic
		&& (fKnownMode != kModeStatic
			|| fKnownAddress != fAddressField->Text()
			|| fKnownNetmask != fNetmaskField->Text()
			|| fKnownGateway != fGatewayField->Text());
}


void
InterfaceAddressView::_RememberFields()
{
	fKnownMode = fLastMode;
	fKnownAddress = fAddressField->Text();
	fKnownNetmask = fNetmaskField->Text();
	fKnownGateway = fGatewayField->Text();
}


/*!	Updates the current settings from the controls. */
void
InterfaceAddressView::_UpdateSettings()
{
	if (_Mode() == kModeStatic && !_ValidateStaticFields()) {
		BAlert* alert = new BAlert(B_TRANSLATE("Invalid network settings"),
			B_TRANSLATE("The static address, netmask, or gateway is invalid. "
				"Please correct the highlighted fields."), B_TRANSLATE("OK"));
		alert->Go(NULL);
		return;
	}

	BNetworkInterfaceAddressSettings address;
	_ConfigureAddress(address);

	if (_SaveAddress(address) == B_OK)
		_RememberFields();
}


/*!	Returns whether net_server configures the \a family automatically if there
	is no saved address for it. This is not the case for IPv4 on interfaces that
	are neither Ethernet nor wireless.
*/
bool
InterfaceAddressView::_IsAutomaticByDefault(int family) const
{
	return family != AF_INET
		|| (strncmp(fInterface.Name(), "/dev/net/", 9) == 0
			&& (fInterface.Flags() & IFF_POINTOPOINT) == 0);
}


/*!	Returns the saved address for the family of this view. If there is none,
	this is what net_server does then.
*/
BNetworkInterfaceAddressSettings
InterfaceAddressView::_SavedAddress() const
{
	BMessage interface;
	fSettings.GetInterface(fInterface.Name(), interface);
	BNetworkInterfaceSettings settings(interface);

	int32 index = settings.FindFirstAddress(fFamily);
	if (index < 0)
		index = settings.FindFirstAddress(AF_UNSPEC);

	BNetworkInterfaceAddressSettings address;
	if (index >= 0)
		address = settings.AddressAt(index);
	else
		address.SetAutoConfigure(_IsAutomaticByDefault(fFamily));

	address.SetFamily(fFamily);
	return address;
}


/*!	Replaces the saved address for the family of this view, and leaves the
	other settings of the interface alone. Shows an alert if that fails.
*/
status_t
InterfaceAddressView::_SaveAddress(
	const BNetworkInterfaceAddressSettings& address)
{
	BMessage interface;
	fSettings.GetInterface(fInterface.Name(), interface);
	BNetworkInterfaceSettings settings(interface);

	settings.SetName(fInterface.Name());

	// If no settings were saved for this interface yet, preserve the default
	// automatic configuration for the sibling address family so changing one
	// family (e.g. disabling IPv6) does not silently disable the other.
	int sibling = fFamily == AF_INET ? AF_INET6 : AF_INET;
	if (settings.CountAddresses() == 0 && _IsAutomaticByDefault(sibling)) {
		BNetworkInterfaceAddressSettings siblingAddress;
		siblingAddress.SetFamily(sibling);
		siblingAddress.SetAutoConfigure(true);
		settings.AddAddress(siblingAddress);
	}

	// Remove previous address for family

	int32 index = settings.FindFirstAddress(fFamily);
	if (index < 0)
		index = settings.FindFirstAddress(AF_UNSPEC);
	if (index >= 0)
		settings.AddressAt(index) = address;
	else
		settings.AddAddress(address);

	// Only replace the addresses, as BNetworkInterfaceSettings does not know
	// everything that can be saved for an interface.
	interface.RemoveName("address");

	// An interface that has been enabled again must not be taken down by this
	if ((fInterface.Flags() & IFF_UP) != 0)
		interface.RemoveName("disabled");

	status_t status = settings.GetMessage(interface);
	if (status == B_OK)
		status = fSettings.AddInterface(interface);

	if (status != B_OK) {
		BString text;
		text.SetToFormat(B_TRANSLATE("Could not save the network settings: %s"),
			strerror(status));
		BAlert* alert = new BAlert(B_TRANSLATE("Network settings error"),
			text.String(), B_TRANSLATE("OK"));
		alert->Go(NULL);
	}

	return status;
}


bool
InterfaceAddressView::_ValidateStaticFields()
{
	BNetworkAddress mask;
	bool validAddress = valid_address_text(fFamily, fAddressField->Text(),
		NULL);
	bool validMask = valid_address_text(fFamily, fNetmaskField->Text(), &mask);
	if (validMask) {
		if (fFamily == AF_INET)
			validMask = valid_ipv4_netmask(mask);
		else if (fFamily == AF_INET6)
			validMask = valid_ipv6_netmask(mask);
	}

	bool validGateway = true;
	BString gatewayText(fGatewayField->Text());
	gatewayText.Trim();
	if (!gatewayText.IsEmpty()) {
		validGateway = valid_address_text(fFamily, gatewayText.String(),
			NULL);
	}

	fAddressField->MarkAsInvalid(!validAddress);
	fNetmaskField->MarkAsInvalid(!validMask);
	fGatewayField->MarkAsInvalid(!validGateway);
	return validAddress && validMask && validGateway;
}


uint32
InterfaceAddressView::_Mode() const
{
	uint32 mode = kModeAuto;
	BMenuItem* item = fModePopUpMenu->FindMarked();
	if (item != NULL)
		mode = item->Message()->what;

	return mode;
}


void
InterfaceAddressView::_ConfigureAddress(
	BNetworkInterfaceAddressSettings& settings)
{
	uint32 mode = _Mode();

	settings.SetFamily(fFamily);
	settings.SetAutoConfigure(mode == kModeAuto);

	settings.Address().Unset();
	settings.Mask().Unset();
	settings.Peer().Unset();
	settings.Broadcast().Unset();
	settings.Gateway().Unset();

	if (mode == kModeStatic) {
		_SetAddress(settings.Address(), fAddressField->Text());
		_SetAddress(settings.Mask(), fNetmaskField->Text());
		_SetAddress(settings.Gateway(), fGatewayField->Text());
	}
}


void
InterfaceAddressView::_SetAddress(BNetworkAddress& address, const char* text)
{
	BString string(text);
	string.Trim();
	if (string.IsEmpty())
		return;

	address.SetTo(string.String(), static_cast<uint16>(0),
		B_NO_ADDRESS_RESOLUTION);
}
