/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "SmpPairing.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include <Autolock.h>
#include <ByteOrder.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/L2CAP/btL2CAP.h>

#include <CommandManager.h>

#ifdef OPENSSL_ENABLED
#	include <openssl/evp.h>
#	include <openssl/rand.h>
#endif

#include "BondStore.h"


// The Security Manager protocol, Bluetooth Core 4.0 Vol 3 Part H

static const uint16 kSmpChannel = 0x0006;
static const bigtime_t kSmpTimeout = 30000000;	// one procedure, 3.4
static const bigtime_t kAbortPollInterval = 250000;
	// how long a receive blocks before Abort() is looked at again

// Commands, 3.3
enum {
	kPairingRequest				= 0x01,
	kPairingResponse			= 0x02,
	kPairingConfirm				= 0x03,
	kPairingRandom				= 0x04,
	kPairingFailed				= 0x05,
	kEncryptionInformation		= 0x06,
	kCentralIdentification		= 0x07,
	kIdentityInformation		= 0x08,
	kIdentityAddressInformation	= 0x09,
	kSecurityRequest			= 0x0b
};

// The reasons of Pairing Failed, 3.5.5
enum {
	kReasonConfirmValueFailed	= 0x04,
	kReasonEncryptionKeySize	= 0x06,
	kReasonUnspecified			= 0x08,
	kReasonInvalidParameters	= 0x0a
};

static const uint8 kDistributeEncryptionKey = 0x01;	// key dist., 3.6.1
static const uint8 kDistributeIdentityKey = 0x02;

static const uint16 kInvalidHandle = 0xffff;


struct smp_pairing_command {
	uint8		code;
	uint8		ioCapability;
	uint8		oobFlag;
	uint8		authentication;
	uint8		maxKeySize;
	uint8		initiatorKeys;
	uint8		responderKeys;
} _PACKED;

struct smp_value_command {
	uint8		code;
	uint8		value[16];	// confirm or random value, LTK or IRK
} _PACKED;


//!	What the responder distributes after encryption, 2.4.3
struct SmpPairing::Keys {
	bool		haveKey;
	bool		haveIdentification;
	bool		haveIdentity;
	linkkey_t	key;
	uint16		ediv;
	uint64		rand;
	linkkey_t	identityKey;
};


//	#pragma mark - SMP crypto


/*	The cryptographic toolbox of LE legacy pairing (2.2): the security
	function e, the confirm value c1 (2.2.3) and the key generation s1
	(2.2.4). Every array has the least significant octet first, as the
	values travel in SMP PDUs. c1 and s1 check out against the sample
	data of the specification (host-testable section begin). */

namespace SmpCrypto {


#ifdef OPENSSL_ENABLED

//!	The security function e: AES-128 on byte-swapped blocks.
static status_t
e(const uint8 k[16], const uint8 in[16], uint8 out[16])
{
	uint8 key[16];
	uint8 block[16];
	for (int i = 0; i < 16; i++) {
		key[i] = k[15 - i];
		block[i] = in[15 - i];
	}

	EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
	if (context == NULL)
		return B_NO_MEMORY;
	int length = 0;
	status_t status = B_ERROR;
	uint8 cipher[16];
	if (EVP_EncryptInit_ex(context, EVP_aes_128_ecb(), NULL, key, NULL) == 1
		&& EVP_CIPHER_CTX_set_padding(context, 0) == 1
		&& EVP_EncryptUpdate(context, cipher, &length, block, 16) == 1
		&& length == 16) {
		status = B_OK;
	}
	EVP_CIPHER_CTX_free(context);
	for (int i = 0; status == B_OK && i < 16; i++)
		out[i] = cipher[15 - i];
	return status;
}


static status_t
Random(uint8* buffer, size_t size)
{
	return RAND_bytes(buffer, size) == 1 ? B_OK : B_ERROR;
}

#else	// without OpenSSL the server builds, but pairs no LE device

static status_t
e(const uint8*, const uint8*, uint8*) { return B_NOT_SUPPORTED; }

static status_t
Random(uint8*, size_t) { return B_NOT_SUPPORTED; }

#endif


/*!	c1 = e(k, e(k, r XOR p1) XOR p2), p1 = pres || preq || rat || iat,
	p2 = padding || ia || ra; the pairing commands go in whole, opcode
	included: seven bytes as sent. */
static status_t
C1(const uint8 k[16], const uint8 r[16], const uint8 preq[7],
	const uint8 pres[7], uint8 initiatorAddressType,
	const uint8 initiatorAddress[6], uint8 responderAddressType,
	const uint8 responderAddress[6], uint8 _confirm[16])
{
	uint8 p1[16];
	p1[0] = initiatorAddressType;
	p1[1] = responderAddressType;
	memcpy(p1 + 2, preq, 7);
	memcpy(p1 + 9, pres, 7);

	uint8 p2[16];
	memcpy(p2, responderAddress, 6);
	memcpy(p2 + 6, initiatorAddress, 6);
	memset(p2 + 12, 0, 4);

	uint8 block[16];
	for (int i = 0; i < 16; i++)
		block[i] = r[i] ^ p1[i];
	status_t status = e(k, block, block);
	if (status != B_OK)
		return status;
	for (int i = 0; i < 16; i++)
		block[i] ^= p2[i];
	return e(k, block, _confirm);
}


/*!	s1(k, r1, r2) = e(k, r'): r' is the least significant 64 bits of r1
	over those of r2.
*/
static status_t
S1(const uint8 k[16], const uint8 r1[16], const uint8 r2[16], uint8 _key[16])
{
	uint8 r[16];
	memcpy(r, r2, 8);
	memcpy(r + 8, r1, 8);
	return e(k, r, _key);
}


}	// namespace SmpCrypto (host-testable section end)


SmpDelegate::~SmpDelegate()
{
}


//	#pragma mark - SmpPairing


SmpPairing::SmpPairing(BondStore* bonds, SmpDelegate* delegate,
	const bdaddr_t& localAddress, uint8 localAddressType)
	:
	fBonds(bonds),
	fDelegate(delegate),
	fLocalAddress(localAddress),
	fLocalAddressType(localAddressType),
	fProcedureLock("smp procedure"),
	fEventLock("smp events"),
	fWaitHandle(kInvalidHandle),
	fEncryptionStatus(BT_OK),
	fEncryptionEnabled(false),
	fAborted(0)
{
	fEncryptionSem = create_sem(0, "smp encryption change");
}


SmpPairing::~SmpPairing()
{
	delete_sem(fEncryptionSem);
}


/*!	Makes every running and future procedure fail with B_CANCELED: the
	receive loops poll the flag, the encryption waiter is woken up into it.
	There is no way back - the owner calls it right before tearing down.
*/
void
SmpPairing::Abort()
{
	atomic_set(&fAborted, 1);
	release_sem(fEncryptionSem);
}


status_t
SmpPairing::PairAndEncrypt(const bdaddr_t& peer, uint8 peerAddressType)
{
	BAutolock procedure(fProcedureLock);
	if (atomic_get(&fAborted) != 0)
		return B_CANCELED;

	uint16 handle;
	status_t status = fDelegate->LeConnectionOf(peer, handle);
	if (status != B_OK) {
		syslog(LOG_ERR, "bluetooth_server: no LE link to %s to pair over\n",
			bdaddrUtils::ToString(peer).String());
		return status;
	}

	int smpSocket = socket(PF_BLUETOOTH, SOCK_STREAM, BLUETOOTH_PROTO_L2CAP);
	if (smpSocket < 0) {
		syslog(LOG_ERR, "bluetooth_server: no socket for the SMP channel: "
			"%s\n", strerror(errno));
		return errno;
	}

	sockaddr_l2cap address;
	memset(&address, 0, sizeof(address));
	address.l2cap_len = sizeof(address);
	address.l2cap_family = AF_BLUETOOTH;
	address.l2cap_cid = kSmpChannel;
	address.l2cap_bdaddr = peer;
	if (connect(smpSocket, (sockaddr*)&address, sizeof(address)) < 0) {
		status = errno;
		close(smpSocket);
		syslog(LOG_ERR, "bluetooth_server: no SMP channel to %s: %s\n",
			bdaddrUtils::ToString(peer).String(), strerror(status));
		return status;
	}

	status = _Pair(smpSocket, handle, peer, peerAddressType,
		system_time() + kSmpTimeout);
	close(smpSocket);
	return status;
}


status_t
SmpPairing::EncryptFromBond(const bdaddr_t& peer)
{
	BAutolock procedure(fProcedureLock);
	if (atomic_get(&fAborted) != 0)
		return B_CANCELED;

	linkkey_t key;
	uint16 ediv;
	uint64 rand;
	uint8 keySize;
	status_t status = fBonds->LeKeyOf(peer, key, ediv, rand, keySize);
	if (status != B_OK) {
		syslog(LOG_ERR, "bluetooth_server: the bond of %s has no usable LE "
			"key: %s\n", bdaddrUtils::ToString(peer).String(),
			strerror(status));
		return status;
	}

	uint16 handle;
	status = fDelegate->LeConnectionOf(peer, handle);
	if (status != B_OK) {
		syslog(LOG_ERR, "bluetooth_server: no LE link to %s to encrypt\n",
			bdaddrUtils::ToString(peer).String());
		return status;
	}

	status = _StartEncryption(handle, rand, ediv, key.l,
		system_time() + kSmpTimeout);
	if (status != B_OK && fEncryptionStatus == BT_PIN_OR_KEY_MISSING) {
		// the device no longer has the key: it pairs again next time
		fBonds->Remove(peer);
	}
	return status;
}


bool
SmpPairing::IsBonded(const bdaddr_t& peer) const
{
	BondRecord record;
	return fBonds->GetBond(peer, record)
		&& record.leAddressType != kLeAddressNone;
}


/*!	LE Connection Update on the open link to \a peer (intervals in
	1.25 ms units, the timeout in 10 ms units). Lives here for its
	delegate: the raw HCI command goes the same way as LE Start
	Encryption. Fire and forget - the controller answers with the LE
	Connection Update Complete subevent, to the server's event thread.
*/
status_t
SmpPairing::UpdateConnectionParameters(const bdaddr_t& peer,
	uint16 intervalMin, uint16 intervalMax, uint16 latency, uint16 timeout)
{
	uint16 handle;
	status_t status = fDelegate->LeConnectionOf(peer, handle);
	if (status != B_OK)
		return status;

	BluetoothCommand<typed_command(hci_cp_le_connection_update)> command(
		OGF_LE_CONTROLLER, OCF_LE_CONNECTION_UPDATE);
	command->handle = B_HOST_TO_LENDIAN_INT16(handle);
	command->conn_interval_min = B_HOST_TO_LENDIAN_INT16(intervalMin);
	command->conn_interval_max = B_HOST_TO_LENDIAN_INT16(intervalMax);
	command->conn_latency = B_HOST_TO_LENDIAN_INT16(latency);
	command->supervision_timeout = B_HOST_TO_LENDIAN_INT16(timeout);
	command->min_ce_length = 0;
	command->max_ce_length = 0;
	return fDelegate->IssueCommand(command.Data(), command.Size());
}


void
SmpPairing::HandleEncryptionChange(uint16 handle, uint8 status, uint8 enabled)
{
	BAutolock locker(fEventLock);
	if (handle != fWaitHandle)
		return;
	fWaitHandle = kInvalidHandle;
	fEncryptionStatus = status;
	fEncryptionEnabled = enabled != 0;
	release_sem(fEncryptionSem);
}


/*!	The controller asks for the key of an encryption the peer started:
	ours all came from peers, so one fits only when the peer asks with
	the very values it gave us.
*/
void
SmpPairing::HandleLongTermKeyRequest(const bdaddr_t& peer, uint16 handle,
	uint64 rand, uint16 ediv)
{
	linkkey_t key;
	uint16 storedEdiv;
	uint64 storedRand;
	uint8 keySize;
	if (fBonds->LeKeyOf(peer, key, storedEdiv, storedRand, keySize) == B_OK
		&& storedEdiv == ediv && storedRand == rand) {
		BluetoothCommand<typed_command(hci_cp_le_ltk_reply)> reply(
			OGF_LE_CONTROLLER, OCF_LE_LTK_REPLY);
		reply->handle = B_HOST_TO_LENDIAN_INT16(handle);
		memcpy(reply->ltk, key.l, sizeof(reply->ltk));
		fDelegate->IssueCommand(reply.Data(), reply.Size());
		return;
	}

	BluetoothCommand<typed_command(hci_cp_le_ltk_negative_reply)> reply(
		OGF_LE_CONTROLLER, OCF_LE_LTK_NEGATIVE_REPLY);
	reply->handle = B_HOST_TO_LENDIAN_INT16(handle);
	fDelegate->IssueCommand(reply.Data(), reply.Size());
}


//!	The pairing itself; the socket is the caller's to close.
status_t
SmpPairing::_Pair(int smpSocket, uint16 handle, const bdaddr_t& peer,
	uint8 peerAddressType, bigtime_t deadline)
{
	// Phase 1: what each side can do and wants (2.3): no input, no
	// output, no OOB data, bonding, keys up to 16 bytes
	const smp_pairing_command request = { kPairingRequest, 0x03, 0, 0x01,
		16, 0, kDistributeEncryptionKey | kDistributeIdentityKey };
	status_t status = _SendPdu(smpSocket, &request, sizeof(request));
	if (status != B_OK)
		return status;

	smp_pairing_command response;
	status = _ReadExpected(smpSocket, deadline, kPairingResponse, &response,
		sizeof(response));
	if (status != B_OK)
		return status;
		// a Secure-Connections-only peer refused here, with Pairing
		// Failed (Authentication Requirements)

	if (response.maxKeySize < 7 || response.maxKeySize > 16) {
		_SendFailed(smpSocket, response.maxKeySize < 7
			? kReasonEncryptionKeySize : kReasonInvalidParameters);
		return B_NOT_ALLOWED;
	}
	uint8 keySize = min_c(request.maxKeySize, response.maxKeySize);

	// Phase 2: confirm values on a zero TK (Just Works, 2.3.5.1)
	const uint8 temporaryKey[16] = {};
	uint8 localRandom[16];
	status = SmpCrypto::Random(localRandom, sizeof(localRandom));

	smp_value_command confirm;
	confirm.code = kPairingConfirm;
	if (status == B_OK) {
		status = SmpCrypto::C1(temporaryKey, localRandom, (uint8*)&request,
			(uint8*)&response, fLocalAddressType, fLocalAddress.b,
			peerAddressType, peer.b, confirm.value);
	}
	if (status != B_OK) {
		_SendFailed(smpSocket, kReasonUnspecified);
			// also when built without a cipher
		return status;
	}
	status = _SendPdu(smpSocket, &confirm, sizeof(confirm));
	if (status != B_OK)
		return status;

	smp_value_command peerConfirm;
	status = _ReadExpected(smpSocket, deadline, kPairingConfirm,
		&peerConfirm, sizeof(peerConfirm));
	if (status != B_OK)
		return status;

	smp_value_command random;
	random.code = kPairingRandom;
	memcpy(random.value, localRandom, sizeof(random.value));
	status = _SendPdu(smpSocket, &random, sizeof(random));
	if (status != B_OK)
		return status;

	smp_value_command peerRandom;
	status = _ReadExpected(smpSocket, deadline, kPairingRandom, &peerRandom,
		sizeof(peerRandom));
	if (status != B_OK)
		return status;

	uint8 check[16];
	status = SmpCrypto::C1(temporaryKey, peerRandom.value, (uint8*)&request,
		(uint8*)&response, fLocalAddressType, fLocalAddress.b,
		peerAddressType, peer.b, check);
	if (status != B_OK) {
		_SendFailed(smpSocket, kReasonUnspecified);
		return status;
	}
	if (memcmp(check, peerConfirm.value, sizeof(check)) != 0) {
		syslog(LOG_ERR, "bluetooth_server: the confirm value of %s does not "
			"check out\n", bdaddrUtils::ToString(peer).String());
		_SendFailed(smpSocket, kReasonConfirmValueFailed);
		return B_NOT_ALLOWED;
	}

	uint8 shortTermKey[16];
	status = SmpCrypto::S1(temporaryKey, peerRandom.value, localRandom,
		shortTermKey);
	if (status != B_OK) {
		_SendFailed(smpSocket, kReasonUnspecified);
		return status;
	}
	memset(shortTermKey + keySize, 0, sizeof(shortTermKey) - keySize);
		// shortened keys lose their most significant octets, 2.3.4

	// encrypt the link with the STK; its EDIV and Rand are zero, 2.4.4.1
	status = _StartEncryption(handle, 0, 0, shortTermKey, deadline);
	memset(shortTermKey, 0, sizeof(shortTermKey));
	if (status != B_OK) {
		_SendFailed(smpSocket, kReasonUnspecified);
		return status;
	}

	// Anything already queued on the SMP socket arrived before the link
	// encrypted, in cleartext: anyone in range could have injected it, so
	// it must never be read back as the distributed keys. A genuine peer
	// distributes its keys only after it sees the encryption complete; at
	// worst the transport reorders the Encryption Change event against the
	// ACL data and a genuine key PDU is dropped here, which fails the
	// pairing closed, to be retried.
	uint8 stale[32];
	while (recv(smpSocket, stale, sizeof(stale), MSG_DONTWAIT) > 0)
		;

	// Phase 3: the peer's keys, 2.4.3
	Keys keys;
	memset(&keys, 0, sizeof(keys));
	status = _ReceiveKeys(smpSocket,
		response.responderKeys & request.responderKeys, deadline, keys);
	if (status != B_OK) {
		// a distribution that broke off midway must not pass for a peer
		// with no keys to give: the pairing failed, to be retried
		memset(&keys, 0, sizeof(keys));
		return status;
	}

	if (keys.haveKey && keys.haveIdentification) {
		status = fBonds->LePairingFinished(peer, peerAddressType, keys.key,
			keys.ediv, keys.rand, keySize, false,
			keys.haveIdentity ? &keys.identityKey : NULL);
			// Just Works authenticates nobody
	} else {
		syslog(LOG_NOTICE, "bluetooth_server: %s distributed no long term "
			"key: encrypted for this connection only\n",
			bdaddrUtils::ToString(peer).String());
		status = B_OK;
	}
	memset(&keys, 0, sizeof(keys));
	return status;
}


status_t
SmpPairing::_ReceiveKeys(int smpSocket, uint8 distributed,
	bigtime_t deadline, Keys& keys)
{
	bool wantKey = (distributed & kDistributeEncryptionKey) != 0;
	bool wantIdentity = (distributed & kDistributeIdentityKey) != 0;

	while ((wantKey && !(keys.haveKey && keys.haveIdentification))
		|| (wantIdentity && !keys.haveIdentity)) {
		uint8 buffer[32];
		ssize_t size;
		status_t status = _ReadPdu(smpSocket, deadline, buffer,
			sizeof(buffer), size);
		if (status != B_OK)
			return status;

		switch (buffer[0]) {
			case kEncryptionInformation:
				if (size != 17)
					break;
				memcpy(keys.key.l, buffer + 1, sizeof(keys.key.l));
				keys.haveKey = true;
				break;
			case kCentralIdentification:
			{
				if (size != 11)
					break;
				uint16 ediv;
				uint64 rand;
				memcpy(&ediv, buffer + 1, sizeof(ediv));
				memcpy(&rand, buffer + 3, sizeof(rand));
				keys.ediv = B_LENDIAN_TO_HOST_INT16(ediv);
				keys.rand = B_LENDIAN_TO_HOST_INT64(rand);
				keys.haveIdentification = true;
				break;
			}
			case kIdentityInformation:
				if (size != 17)
					break;
				memcpy(keys.identityKey.l, buffer + 1,
					sizeof(keys.identityKey.l));
				keys.haveIdentity = true;
				break;
			default:
				// the identity address (private addresses are not
				// resolved yet), a signing key or something newer
				break;
		}
	}
	return B_OK;
}


status_t
SmpPairing::_SendPdu(int smpSocket, const void* pdu, size_t size)
{
	ssize_t written = send(smpSocket, pdu, size, 0);
	if (written < 0)
		return errno;
	return written == (ssize_t)size ? B_OK : B_ERROR;
}


/*!	One PDU. A Security Request is let pass (we are pairing already),
	a Pairing Failed of the peer ends the procedure here.
*/
status_t
SmpPairing::_ReadPdu(int smpSocket, bigtime_t deadline, void* buffer,
	size_t bufferSize, ssize_t& _size)
{
	while (true) {
		if (atomic_get(&fAborted) != 0)
			return B_CANCELED;
		bigtime_t remaining = deadline - system_time();
		if (remaining <= 0)
			return B_TIMED_OUT;
		// in short slices, so that Abort() does not wait out the timeout
		if (remaining > kAbortPollInterval)
			remaining = kAbortPollInterval;
		timeval timeout;
		timeout.tv_sec = remaining / 1000000;
		timeout.tv_usec = remaining % 1000000;
		setsockopt(smpSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout,
			sizeof(timeout));

		ssize_t size = recv(smpSocket, buffer, bufferSize, 0);
		if (size < 0) {
			if (errno == EWOULDBLOCK || errno == EAGAIN
				|| errno == ETIMEDOUT || errno == B_INTERRUPTED) {
				continue;
			}
			return errno;
		}
		if (size == 0)
			return ECONNRESET;

		uint8 code = ((uint8*)buffer)[0];
		if (code == kSecurityRequest)
			continue;
		if (code == kPairingFailed) {
			syslog(LOG_ERR, "bluetooth_server: the peer gave up the "
				"pairing (reason %#x)\n",
				size >= 2 ? ((uint8*)buffer)[1] : 0);
			return B_NOT_ALLOWED;
		}
		_size = size;
		return B_OK;
	}
}


//!	The one PDU the protocol allows next, into \a pdu whole.
status_t
SmpPairing::_ReadExpected(int smpSocket, bigtime_t deadline, uint8 code,
	void* pdu, size_t size)
{
	uint8 buffer[32];
	ssize_t readSize;
	status_t status = _ReadPdu(smpSocket, deadline, buffer, sizeof(buffer),
		readSize);
	if (status != B_OK)
		return status;
	if (buffer[0] != code || readSize != (ssize_t)size) {
		_SendFailed(smpSocket, kReasonInvalidParameters);
		return B_BAD_DATA;
	}
	memcpy(pdu, buffer, size);
	return B_OK;
}


void
SmpPairing::_SendFailed(int smpSocket, uint8 reason)
{
	uint8 failed[2] = { kPairingFailed, reason };
	_SendPdu(smpSocket, failed, sizeof(failed));
}


/*!	LE Start Encryption, and the Encryption Change event for it. */
status_t
SmpPairing::_StartEncryption(uint16 handle, uint64 rand, uint16 ediv,
	const uint8 key[16], bigtime_t deadline)
{
	{
		BAutolock locker(fEventLock);
		while (acquire_sem_etc(fEncryptionSem, 1, B_RELATIVE_TIMEOUT, 0)
				== B_OK)
			;	// a change nobody waited for anymore
		// the drain can have eaten the one token Abort() releases: look at
		// the flag before issuing anything (and again every slice below)
		if (atomic_get(&fAborted) != 0)
			return B_CANCELED;
		fWaitHandle = handle;
		fEncryptionStatus = BT_OK;
		fEncryptionEnabled = false;
	}

	BluetoothCommand<typed_command(hci_cp_le_start_encryption)> command(
		OGF_LE_CONTROLLER, OCF_LE_START_ENCRYPTION);
	command->handle = B_HOST_TO_LENDIAN_INT16(handle);
	command->rand = B_HOST_TO_LENDIAN_INT64(rand);
	command->ediv = B_HOST_TO_LENDIAN_INT16(ediv);
	memcpy(command->ltk, key, sizeof(command->ltk));
	status_t status
		= fDelegate->IssueCommand(command.Data(), command.Size());
	memset(command->ltk, 0, sizeof(command->ltk));
	if (status != B_OK)
		return status;

	// in short slices, like the socket reads: an unbreakable wait here
	// would hold the procedure lock against the teardown for the whole
	// deadline when the Encryption Change never comes
	do {
		if (atomic_get(&fAborted) != 0) {
			status = B_CANCELED;
			break;
		}
		bigtime_t remaining = deadline - system_time();
		if (remaining <= 0) {
			status = B_TIMED_OUT;
			break;
		}
		if (remaining > kAbortPollInterval)
			remaining = kAbortPollInterval;
		status = acquire_sem_etc(fEncryptionSem, 1, B_RELATIVE_TIMEOUT,
			remaining);
	} while (status == B_TIMED_OUT || status == B_INTERRUPTED);

	BAutolock locker(fEventLock);
	fWaitHandle = kInvalidHandle;
	if (atomic_get(&fAborted) != 0)
		return B_CANCELED;
	if (status != B_OK)
		return B_TIMED_OUT;
	if (fEncryptionStatus != BT_OK || !fEncryptionEnabled) {
		syslog(LOG_ERR, "bluetooth_server: the LE link would not encrypt "
			"(%#x)\n", fEncryptionStatus);
		return B_NOT_ALLOWED;
	}
	return B_OK;
}
