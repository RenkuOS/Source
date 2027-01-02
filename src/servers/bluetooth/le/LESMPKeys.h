/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_SMP_KEYS_H_
#define _LE_SMP_KEYS_H_


#include <OS.h>

#include "LESMPInitiator.h"


namespace Bluetooth {


/*!	What a pairing leaves for the next connections (Core 5.4, Vol 3, Part H,
	2.4).
*/
struct LESMPKeys {
	bool		hasLongTermKey;
	uint8		longTermKey[16];
		// Secure Connections: the key both sides computed; legacy pairing:
		// the one the device sent, with its ediv and rand
	uint16		ediv;
	uint8		rand[8];

	bool		hasIdentity;
	uint8		identityType;
	uint8		identity[6];
	bool		hasIRK;
		// only with an identity
	uint8		irk[16];
};


/*!	Takes the keys the device distributes after the pairing \a result, once
	the link is encrypted with its key, until \a deadline.

	Only the keys agreed on in this pairing are taken, each once, and never a
	long term key with Secure Connections, where it would replace the one
	both sides computed. Others are ignored; the order does not matter. One
	that was agreed on and has the wrong size is B_BAD_DATA.

	\a socket must give no key that came before the link was encrypted
	(LEPassesToLink()).
*/
status_t LESMPReceiveKeys(int socket, const LESMPResult& result,
	LESMPKeys& keys, bigtime_t deadline);


} // namespace Bluetooth


#endif	// _LE_SMP_KEYS_H_
