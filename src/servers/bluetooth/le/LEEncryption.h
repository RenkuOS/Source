/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_ENCRYPTION_H_
#define _LE_ENCRYPTION_H_


/*!	What depends on an LE link being encrypted. */


#include <SupportDefs.h>
#include <stddef.h>

#include <bluetooth/L2CAP/btL2CAP.h>

#include "LESMPChannel.h"


namespace Bluetooth {


/*!	Whether a PDU of a device may go to what serves its link (the pairing,
	the ATT client): everything on an encrypted link, but on one that is not
	only what makes up the pairing itself. The keys of a pairing and all of
	ATT, and with it the input of keyboards and mice, could come from anyone
	there. \a encrypted is the state when the PDU came, which only the
	kernel knows (L2CAP_FIXED_ENCRYPTED): a PDU may wait in a socket while
	the link becomes encrypted.
*/
static inline bool
LEPassesToLink(uint16 cid, const uint8* pdu, size_t length, bool encrypted)
{
	if (encrypted)
		return true;
	return cid == L2CAP_CID_SMP && length > 0
		&& (pdu[0] < LE_SMP_ENCRYPTION_INFORMATION
			|| pdu[0] > LE_SMP_SIGNING_INFORMATION);
}


/*!	Whether a link is encrypted after an Encryption Change, or with
	\a keyRefresh an Encryption Key Refresh Complete, with these parameters
	(status, handle, and whether it is enabled in the first). Encryption that
	failed, also when it was to start again with another key, leaves none.
*/
static inline bool
LEEncryptedAfter(bool keyRefresh, const uint8* parameters, size_t length)
{
	if (length < 3 || parameters[0] != 0)
		return false;
	return keyRefresh || (length >= 4 && parameters[3] != 0);
}


} // namespace Bluetooth


#endif	// _LE_ENCRYPTION_H_
