/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	The keys a device distributes after a pairing (LESMPReceiveKeys()), from
	a simulated device that does it wrong: keys nobody agreed on, a long term
	key with Secure Connections, keys before the link is encrypted, twice,
	in another order, or of the wrong size.

	Each PDU goes the way it goes in bluetooth_server: with the state of the
	link when it came, through LEPassesToLink(), into the socket of the
	link. Host only (run.sh).
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <OS.h>

#include "LEEncryption.h"
#include "LELog.h"
#include "LESMPKeys.h"


using namespace Bluetooth;


namespace Bluetooth {

void
LELog(int32 level, const char* component, const char* format, ...)
{
	if (getenv("SMP_TEST_VERBOSE") == NULL)
		return;
	va_list args;
	va_start(args, format);
	printf("    [%s] ", component);
	vprintf(format, args);
	printf("\n");
	va_end(args);
}

} // namespace Bluetooth


static int sFailures = 0;
static int sChecks = 0;


static void
Check(bool condition, const char* what)
{
	sChecks++;
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


//! a device and its link
class Device {
public:
	Device()
		:
		encrypted(false)
	{
#ifdef __APPLE__
		const int kType = SOCK_DGRAM;
#else
		const int kType = SOCK_SEQPACKET;
#endif
		if (socketpair(AF_UNIX, kType, 0, fSockets) != 0) {
			perror("socketpair");
			exit(2);
		}
	}

	~Device()
	{
		close(fSockets[0]);
		close(fSockets[1]);
	}

	void Send(uint8 code, uint8 fill, size_t length)
	{
		uint8 pdu[40];
		memset(pdu, fill, sizeof(pdu));
		pdu[0] = code;
		_Send(pdu, length);
	}

	void SendLongTermKey(uint8 fill)
	{
		Send(LE_SMP_ENCRYPTION_INFORMATION, fill, 17);
	}

	void SendIdentification(uint8 fill)
	{
		Send(LE_SMP_CENTRAL_IDENTIFICATION, fill, 11);
	}

	void SendIdentityKey(uint8 fill)
	{
		Send(LE_SMP_IDENTITY_INFORMATION, fill, 17);
	}

	void SendIdentityAddress(uint8 type, uint8 fill)
	{
		uint8 pdu[8] = { LE_SMP_IDENTITY_ADDRESS, type, fill, fill, fill,
			fill, fill, fill };
		_Send(pdu, sizeof(pdu));
	}

	status_t Receive(const LESMPResult& result, LESMPKeys& keys)
	{
		return LESMPReceiveKeys(fSockets[0], result, keys,
			system_time() + 200000);
	}

	bool encrypted;

private:
	void _Send(const uint8* pdu, size_t length)
	{
		if (LEPassesToLink(L2CAP_CID_SMP, pdu, length, encrypted))
			send(fSockets[1], pdu, length, 0);
	}

	int fSockets[2];
};


static LESMPResult
Result(bool secureConnections, uint8 keys)
{
	LESMPResult result;
	memset(&result, 0, sizeof(result));
	result.secureConnections = secureConnections;
	result.bonding = true;
	result.keySize = 16;
	result.responderKeys = keys;
	memset(result.key, 0x5c, sizeof(result.key));
		// Secure Connections: the long term key; legacy: the short term one
	return result;
}


static bool
Is(const uint8* data, uint8 fill, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		if (data[i] != fill)
			return false;
	}
	return true;
}


static const uint8 kBoth = LE_SMP_KEY_ENCRYPTION | LE_SMP_KEY_IDENTITY;


static void
TestAsAgreed()
{
	LESMPKeys keys;
	{
		Device device;
		device.encrypted = true;
		device.SendIdentityKey(0x33);
		device.SendIdentityAddress(1, 0xc4);
		status_t status = device.Receive(Result(true, LE_SMP_KEY_IDENTITY),
			keys);
		Check(status == B_OK && keys.hasLongTermKey
			&& Is(keys.longTermKey, 0x5c, 16) && keys.ediv == 0
			&& Is(keys.rand, 0, 8), "SC: the key both sides computed");
		Check(keys.hasIdentity && keys.identityType == 1
			&& Is(keys.identity, 0xc4, 6) && keys.hasIRK
			&& Is(keys.irk, 0x33, 16), "SC: the identity of the device");
	}
	{
		Device device;
		device.encrypted = true;
		device.SendLongTermKey(0x11);
		device.SendIdentification(0x22);
		device.SendIdentityKey(0x33);
		device.SendIdentityAddress(0, 0x44);
		status_t status = device.Receive(Result(false, kBoth), keys);
		Check(status == B_OK && keys.hasLongTermKey
			&& Is(keys.longTermKey, 0x11, 16) && keys.ediv == 0x2222
			&& Is(keys.rand, 0x22, 8) && keys.hasIRK && keys.hasIdentity,
			"legacy: the device's long term key and identity");
	}
	{
		Device device;
		status_t status = device.Receive(Result(false, 0), keys);
		Check(status == B_OK && !keys.hasLongTermKey && !keys.hasIdentity,
			"no keys agreed on: done at once, no long term key");
	}
	{
		Device device;
		device.encrypted = true;
		device.SendIdentityKey(0x33);
		Check(device.Receive(Result(true, LE_SMP_KEY_IDENTITY), keys)
				== B_TIMED_OUT && !keys.hasLongTermKey,
			"a key that does not come: timed out, nothing left");
	}
}


static void
TestNotAgreed()
{
	LESMPKeys keys;
	{
		Device device;
		device.encrypted = true;
		device.SendLongTermKey(0xee);
		device.SendIdentification(0xee);
		device.SendIdentityKey(0x33);
		device.SendIdentityAddress(1, 0xc4);
		status_t status = device.Receive(Result(true, LE_SMP_KEY_IDENTITY),
			keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x5c, 16)
			&& keys.ediv == 0 && Is(keys.rand, 0, 8) && keys.hasIRK,
			"SC and a long term key from the device: not taken");
	}
	{
		// the result should not say so with SC; if it does, all the same
		Device device;
		device.encrypted = true;
		device.SendLongTermKey(0xee);
		device.SendIdentification(0xee);
		status_t status = device.Receive(Result(true, LE_SMP_KEY_ENCRYPTION),
			keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x5c, 16)
			&& keys.ediv == 0, "nor when it was in the key distribution");
	}
	{
		Device device;
		device.encrypted = true;
		device.SendIdentityKey(0xee);
		device.SendIdentityAddress(1, 0xee);
		device.Send(LE_SMP_SIGNING_INFORMATION, 0xee, 17);
		device.SendLongTermKey(0x11);
		device.SendIdentification(0x22);
		status_t status = device.Receive(
			Result(false, LE_SMP_KEY_ENCRYPTION), keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x11, 16)
			&& !keys.hasIdentity && !keys.hasIRK && Is(keys.irk, 0, 16),
			"an identity and a signing key not agreed on: not taken");
	}
}


static void
TestBeforeEncryption()
{
	LESMPKeys keys;
	{
		Device device;
		device.SendIdentityKey(0xee);
		device.SendIdentityAddress(1, 0xee);
		device.encrypted = true;
		device.SendIdentityKey(0x33);
		device.SendIdentityAddress(1, 0xc4);
		status_t status = device.Receive(Result(true, LE_SMP_KEY_IDENTITY),
			keys);
		Check(status == B_OK && Is(keys.irk, 0x33, 16)
			&& Is(keys.identity, 0xc4, 6),
			"an identity sent before the encryption: the one after it counts");
	}
	{
		Device device;
		device.SendLongTermKey(0xee);
		device.SendIdentification(0xee);
		device.encrypted = true;
		device.SendLongTermKey(0x11);
		device.SendIdentification(0x22);
		status_t status = device.Receive(
			Result(false, LE_SMP_KEY_ENCRYPTION), keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x11, 16)
			&& keys.ediv == 0x2222, "legacy, a long term key before it: same");
	}
	{
		Device device;
		device.SendLongTermKey(0xee);
		device.SendIdentification(0xee);
		device.encrypted = true;
		Check(device.Receive(Result(false, LE_SMP_KEY_ENCRYPTION), keys)
				== B_TIMED_OUT && !keys.hasLongTermKey,
			"only keys from before it: no keys");
	}
	{
		// the pairing itself goes on without encryption
		uint8 pdu[2] = { LE_SMP_PAIRING_RANDOM, 0 };
		bool passes = LEPassesToLink(L2CAP_CID_SMP, pdu, 2, false);
		for (uint8 code = 0; code < 0x10; code++) {
			pdu[0] = code;
			bool key = code >= LE_SMP_ENCRYPTION_INFORMATION
				&& code <= LE_SMP_SIGNING_INFORMATION;
			passes &= LEPassesToLink(L2CAP_CID_SMP, pdu, 2, false) != key
				&& LEPassesToLink(L2CAP_CID_SMP, pdu, 2, true);
		}
		Check(passes && !LEPassesToLink(L2CAP_CID_SMP, pdu, 0, false),
			"only the keys wait for the encryption, not the pairing");
	}
}


static void
TestDisorder()
{
	LESMPKeys keys;
	{
		Device device;
		device.encrypted = true;
		device.SendLongTermKey(0x11);
		device.SendLongTermKey(0xee);
		device.SendIdentityKey(0x33);
		device.SendIdentityKey(0xee);
		device.SendIdentityAddress(1, 0xc4);
		device.SendIdentityAddress(1, 0xee);
		device.SendIdentification(0x22);
		status_t status = device.Receive(Result(false, kBoth), keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x11, 16)
			&& Is(keys.irk, 0x33, 16) && Is(keys.identity, 0xc4, 6),
			"keys sent twice: the first ones stay");
	}
	{
		Device device;
		device.encrypted = true;
		device.SendIdentityAddress(1, 0xc4);
		device.SendIdentification(0x22);
		device.SendIdentityKey(0x33);
		device.SendLongTermKey(0x11);
		status_t status = device.Receive(Result(false, kBoth), keys);
		Check(status == B_OK && Is(keys.longTermKey, 0x11, 16)
			&& keys.ediv == 0x2222 && keys.hasIRK
			&& Is(keys.identity, 0xc4, 6), "keys in another order: taken");
	}
	{
		const size_t kLengths[] = { 1, 16, 18, 32 };
		bool refused = true;
		for (size_t i = 0; i < B_COUNT_OF(kLengths); i++) {
			Device device;
			device.encrypted = true;
			device.Send(LE_SMP_ENCRYPTION_INFORMATION, 0xee, kLengths[i]);
			device.SendLongTermKey(0x11);
			device.SendIdentification(0x22);
			refused &= device.Receive(Result(false, LE_SMP_KEY_ENCRYPTION),
				keys) == B_BAD_DATA && !keys.hasLongTermKey;
		}
		Check(refused, "a long term key of the wrong size: refused");
	}
	{
		Device device;
		device.encrypted = true;
		device.Send(LE_SMP_PAIRING_FAILED, LE_SMP_REASON_UNSPECIFIED, 2);
		Check(device.Receive(Result(true, LE_SMP_KEY_IDENTITY), keys)
				== B_PERMISSION_DENIED && !keys.hasLongTermKey,
			"Pairing Failed instead of the keys: no keys");
	}
}


static void
TestIdentity()
{
	struct {
		uint8	type;
		uint8	address;
		uint8	key;
		bool	identity;
		bool	resolves;
		const char* what;
	} cases[] = {
		{ 0, 0x00, 0x33, false, false, "an identity address of zeros: none" },
		{ 1, 0x44, 0x33, false, false,
			"a resolvable address as the identity: none" },
		{ 7, 0xc4, 0x33, false, false, "an unknown address type: none" },
		{ 0, 0x44, 0x00, true, false,
			"a key of zeros: an identity, nothing to resolve with" }
	};
	for (size_t i = 0; i < B_COUNT_OF(cases); i++) {
		Device device;
		device.encrypted = true;
		device.SendIdentityKey(cases[i].key);
		device.SendIdentityAddress(cases[i].type, cases[i].address);
		LESMPKeys keys;
		status_t status = device.Receive(Result(true, LE_SMP_KEY_IDENTITY),
			keys);
		Check(status == B_OK && keys.hasLongTermKey
			&& keys.hasIdentity == cases[i].identity
			&& keys.hasIRK == cases[i].resolves, cases[i].what);
	}
}


int
main()
{
	TestAsAgreed();
	TestNotAgreed();
	TestBeforeEncryption();
	TestDisorder();
	TestIdentity();
	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
