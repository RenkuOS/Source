/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef _BLUETOOTH_NOTIFICATIONS_H_
#define _BLUETOOTH_NOTIFICATIONS_H_


#include <SupportDefs.h>
#include <bluetooth/bluetooth.h>


struct ServerRemoteDevice;


/*!	What happens to the remote devices, told with the system notifications
	instead of windows of their own. A click opens the Bluetooth preferences.
*/
namespace Notifications {

void	Connected(const ServerRemoteDevice* device);
void	Disconnected(const ServerRemoteDevice* device);
void	Paired(const ServerRemoteDevice* device, bool success);
// the device refused the key kept for it: it has to be paired again
void	KeyRefused(const ServerRemoteDevice* device);

// a pairing that needs the user: the number both devices show, to compare
// (or, without showCode, only the question whether to pair). The answer goes
// to the server, see PairingConfirmationWindow. Returns false without asking
// if the user is still being asked about another device.
bool	ConfirmPairing(const ServerRemoteDevice* device, uint32 passkey,
			bool showCode, int32 hciId);
// the number to type on a keyboard
void	ShowPasskey(const ServerRemoteDevice* device, uint32 passkey);
// the pairing ended, with or without an answer
void	ClosePairingWindows(const bdaddr_t& address);

}


#endif	// _BLUETOOTH_NOTIFICATIONS_H_
