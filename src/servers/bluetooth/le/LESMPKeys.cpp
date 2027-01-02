/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LESMPKeys.h"

#include <string.h>

#include "LELog.h"
#include "LESMPChannel.h"


namespace Bluetooth {


#define LOG(level, format, args...) LELog(level, "smp", format, ##args)


// the PDUs the keys come in
enum {
	kLongTermKey		= 0x01,
	kIdentification		= 0x02,
	kIdentityKey		= 0x04,
	kIdentityAddress	= 0x08
};


/*!	An identity address is a public or a static random one (the top two bits
	11). Some devices send zeros for none.
*/
static bool
IsIdentityAddress(uint8 type, const uint8 address[6])
{
	static const uint8 kNone[6] = { 0 };
	if (memcmp(address, kNone, sizeof(kNone)) == 0)
		return false;
	return type == 0 || (type == 1 && (address[5] & 0xc0) == 0xc0);
}


status_t
LESMPReceiveKeys(int socket, const LESMPResult& result, LESMPKeys& keys,
	bigtime_t deadline)
{
	memset(&keys, 0, sizeof(keys));

	uint8 missing = 0;
	if (result.secureConnections) {
		keys.hasLongTermKey = true;
		memcpy(keys.longTermKey, result.key, sizeof(keys.longTermKey));
	} else if ((result.responderKeys & LE_SMP_KEY_ENCRYPTION) != 0)
		missing |= kLongTermKey | kIdentification;
	if ((result.responderKeys & LE_SMP_KEY_IDENTITY) != 0)
		missing |= kIdentityKey | kIdentityAddress;

	status_t status = B_OK;
	while (missing != 0 && status == B_OK) {
		uint8 packet[32];
		size_t length = 0;
		status = SMPReceive(socket, packet, sizeof(packet), length, deadline);
		if (status != B_OK)
			break;

		uint8 key = 0;
		size_t size = 17;
		switch (packet[0]) {
			case LE_SMP_ENCRYPTION_INFORMATION:
				key = kLongTermKey;
				break;
			case LE_SMP_CENTRAL_IDENTIFICATION:
				key = kIdentification;
				size = 11;
				break;
			case LE_SMP_IDENTITY_INFORMATION:
				key = kIdentityKey;
				break;
			case LE_SMP_IDENTITY_ADDRESS:
				key = kIdentityAddress;
				size = 8;
				break;
			case LE_SMP_PAIRING_FAILED:
				status = B_PERMISSION_DENIED;
				continue;
		}

		if ((missing & key) == 0) {
			LOG(LE_LOG_ERROR, "%s ignored: %s", SMPCodeName(packet[0]),
				key != 0 ? "not agreed on, or sent twice" : "not expected");
		} else if (length != size) {
			LOG(LE_LOG_ERROR, "%s of %u bytes", SMPCodeName(packet[0]),
				(unsigned)length);
			status = B_BAD_DATA;
		} else {
			missing &= ~key;
			if (key == kLongTermKey)
				memcpy(keys.longTermKey, packet + 1, 16);
			else if (key == kIdentification) {
				keys.ediv = packet[1] | packet[2] << 8;
				memcpy(keys.rand, packet + 3, 8);
			} else if (key == kIdentityKey)
				memcpy(keys.irk, packet + 1, 16);
			else {
				keys.identityType = packet[1];
				memcpy(keys.identity, packet + 2, 6);
			}
		}
		SMPClearSecret(packet, sizeof(packet));
	}

	if (status != B_OK) {
		SMPClearSecret(&keys, sizeof(keys));
		return status;
	}

	static const uint8 kNoKey[16] = { 0 };
	if (!result.secureConnections) {
		keys.hasLongTermKey = memcmp(keys.longTermKey, kNoKey, 16) != 0;
			// not sent, or not a key
	}
	keys.hasIdentity = (result.responderKeys & LE_SMP_KEY_IDENTITY) != 0
		&& IsIdentityAddress(keys.identityType, keys.identity);
	keys.hasIRK = keys.hasIdentity && memcmp(keys.irk, kNoKey, 16) != 0;
	return B_OK;
}


} // namespace Bluetooth
