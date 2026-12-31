/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _PAIRING_CONFIRMATION_WINDOW_H_
#define _PAIRING_CONFIRMATION_WINDOW_H_


#include <Window.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>


class BMessageRunner;


// What the window tells the application: "hci_id", "bdaddr" and "accept".
static const uint32 kMsgUserConfirmationReply = 'btUc';

// Tells the window that the pairing has ended: it closes without an answer.
static const uint32 kMsgPairingEnded = 'btPe';


/*!	Shows the six digit code of a numeric comparison and asks whether it
	matches the one the device shows, or, without \a showCode, only asks
	whether to pair (Just Works). Closing the window, or no answer for 30
	seconds, rejects the pairing.
*/
class PairingConfirmationWindow : public BWindow {
public:
								PairingConfirmationWindow(hci_id hid,
									bdaddr_t address, uint32 passkey,
									const char* name, bool showCode);
	virtual						~PairingConfirmationWindow();

	virtual	void				MessageReceived(BMessage* message);
	virtual	bool				QuitRequested();

private:
			void				_Answer(bool accept);

			hci_id				fHid;
			bdaddr_t			fAddress;
			bool				fAnswered;
			BMessageRunner*		fTimeout;
};


#endif	// _PAIRING_CONFIRMATION_WINDOW_H_
