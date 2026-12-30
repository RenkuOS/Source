/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "Notifications.h"

#include <Alert.h>
#include <Catalog.h>
#include <Messenger.h>
#include <Notification.h>
#include <String.h>

#include <syslog.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetoothserver_p.h>

#include "LocalDeviceImpl.h"
#include "PairingConfirmationWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Notifications"


namespace {


BString
DeviceName(const ServerRemoteDevice* device)
{
	if (!device->friendly_name.IsEmpty())
		return device->friendly_name;

	BString name(B_TRANSLATE("Bluetooth device %address%"));
	name.ReplaceFirst("%address%",
		bdaddrUtils::ToString(device->bdaddr).String());
	return name;
}


void
Send(const ServerRemoteDevice* device, notification_type type,
	const char* title, const char* content)
{
	BNotification notification(type);
	notification.SetGroup(B_TRANSLATE("Bluetooth"));
	// one notification per device: the newest replaces the older
	notification.SetMessageID(bdaddrUtils::ToString(device->bdaddr));
	notification.SetTitle(title);

	BString text(content);
	text.ReplaceAll("%device%", DeviceName(device).String());
	notification.SetContent(text);

	notification.SetOnClickApp(BLUETOOTH_APP_SIGNATURE);
	notification.Send();
}


}	// namespace


void
Notifications::Connected(const ServerRemoteDevice* device)
{
	if (device == NULL)
		return;
	Send(device, B_INFORMATION_NOTIFICATION, B_TRANSLATE("Connected"),
		B_TRANSLATE("%device% is connected."));
}


void
Notifications::Disconnected(const ServerRemoteDevice* device)
{
	if (device == NULL)
		return;
	Send(device, B_INFORMATION_NOTIFICATION, B_TRANSLATE("Disconnected"),
		B_TRANSLATE("%device% is disconnected."));
}


void
Notifications::Paired(const ServerRemoteDevice* device, bool success)
{
	if (device == NULL)
		return;
	if (success) {
		Send(device, B_INFORMATION_NOTIFICATION, B_TRANSLATE("Paired"),
			B_TRANSLATE("%device% is paired and connects when it is switched "
				"on."));
	} else {
		Send(device, B_ERROR_NOTIFICATION, B_TRANSLATE("Pairing failed"),
			B_TRANSLATE("%device% could not be paired. Put it in pairing mode "
				"and try again."));
	}
}


void
Notifications::KeyRefused(const ServerRemoteDevice* device)
{
	if (device == NULL)
		return;
	Send(device, B_ERROR_NOTIFICATION, B_TRANSLATE("Pairing lost"),
		B_TRANSLATE("%device% no longer accepts this computer. Remove the "
			"computer from the device's own list if it has one, then pair it "
			"again."));
}


namespace {

// the window of the pairing under way, if any: a messenger, as the window
// deletes itself when it is answered
BMessenger sPairingWindow;
bdaddr_t sPairingAddress;


BString
FormatPasskey(uint32 passkey)
{
	BString text;
	text.SetToFormat("%06" B_PRIu32, passkey % 1000000);
	return text;
}


/*!	Whether the user is looking at the window of another device: it must not
	be replaced by one that looks the same.
*/
bool
IsAskingAboutOther(const bdaddr_t& address)
{
	return sPairingWindow.IsValid()
		&& !bdaddrUtils::Compare(address, sPairingAddress);
}

}	// namespace


bool
Notifications::ConfirmPairing(const ServerRemoteDevice* device,
	uint32 passkey, bool showCode, int32 hciId)
{
	if (IsAskingAboutOther(device->bdaddr))
		return false;
	ClosePairingWindows(device->bdaddr);

	PairingConfirmationWindow* window = new PairingConfirmationWindow(hciId,
		device->bdaddr, passkey, device->friendly_name.String(), showCode);
	sPairingAddress = device->bdaddr;
	sPairingWindow = BMessenger(window);
	window->Show();
	return true;
}


void
Notifications::ShowPasskey(const ServerRemoteDevice* device, uint32 passkey)
{
	if (device == NULL)
		return;
	if (IsAskingAboutOther(device->bdaddr)) {
		syslog(LOG_WARNING, "bluetooth_server: the passkey for %s is not shown "
			"while the user is asked about another device\n",
			bdaddrUtils::ToString(device->bdaddr).String());
		return;
	}
	ClosePairingWindows(device->bdaddr);

	BString text(B_TRANSLATE("To pair %device%, type on it:\n\n%passkey%\n\n"
		"then press Enter."));
	text.ReplaceAll("%device%", DeviceName(device).String());
	text.ReplaceAll("%passkey%", FormatPasskey(passkey).String());

	BAlert* alert = new BAlert(B_TRANSLATE("Bluetooth pairing"), text.String(),
		B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL, B_INFO_ALERT);
	alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
	sPairingAddress = device->bdaddr;
	sPairingWindow = BMessenger(alert);
	alert->Go(NULL);
}


void
Notifications::ClosePairingWindows(const bdaddr_t& address)
{
	if (!bdaddrUtils::Compare(address, sPairingAddress))
		return;
	if (sPairingWindow.IsValid()) {
		// the first is for a PairingConfirmationWindow, which would send an
		// answer otherwise, the second for the alert with a passkey
		sPairingWindow.SendMessage(kMsgPairingEnded);
		sPairingWindow.SendMessage(B_QUIT_REQUESTED);
	}
	sPairingWindow = BMessenger();
}
