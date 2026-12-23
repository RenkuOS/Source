/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef _BLUETOOTH_NOTIFICATIONS_H_
#define _BLUETOOTH_NOTIFICATIONS_H_


#include <SupportDefs.h>
#include <bluetooth/bluetooth.h>


struct ServerRemoteDevice;

// sent to the server when the user answered a pairing confirmation:
// "hci_id", "bdaddr", and "which" (1: pair)
static const uint32 kMsgPairingConfirmation = 'btPC';


/*!	What happens to the remote devices, told with the system notifications
	instead of windows of their own. A click opens the Bluetooth preferences.
*/
namespace Notifications {

void	Connected(const ServerRemoteDevice* device);
void	Disconnected(const ServerRemoteDevice* device);
void	Paired(const ServerRemoteDevice* device, bool success);
// the device refused the key kept for it: it has to be paired again
void	KeyRefused(const ServerRemoteDevice* device);

// a pairing that needs the user: the number both devices show, to compare,
// or the one to type on a keyboard. Closed when the pairing ends.
void	ConfirmPairing(const ServerRemoteDevice* device, uint32 passkey,
			int32 hciId);
// a device that connected by itself and has no number to compare
void	AuthorizePairing(const ServerRemoteDevice* device, int32 hciId);
void	ShowPasskey(const ServerRemoteDevice* device, uint32 passkey);
void	ClosePairingWindows(const bdaddr_t& address);

}


#endif	// _BLUETOOTH_NOTIFICATIONS_H_
