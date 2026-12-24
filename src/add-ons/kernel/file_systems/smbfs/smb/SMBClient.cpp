/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "SMBClient.h"

#include "aes.h"
#include "md5.h"
#include "ntlm.h"
#include "platform.h"
#include "sha256.h"
#include "spnego.h"
#include "zeroize.h"
#include "SMBBuffer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef SMB_HOST_TEST
#	define SMBDEBUG(...) fprintf(stderr, "smbdebug: " __VA_ARGS__)
#elif defined(SMB_KERNEL_DEBUG)
#	include <KernelExport.h>
#	define SMBDEBUG(...) dprintf("smbdebug: " __VA_ARGS__)
#else
#	define SMBDEBUG(...)
#endif

#ifdef SMB_HOST_TEST
#	include <arpa/inet.h>
#	include <errno.h>
#	include <netdb.h>
#	include <netinet/in.h>
#	include <sys/socket.h>
#	include <unistd.h>
#else
#	include <arpa/inet.h>
#	include <errno.h>
#	include <netdb.h>
#	include <unistd.h>
#endif


// allocates memory in a way that works in both environments: the kernel
// module links against the kernel malloc, the host test against libc's
static void*
smb_alloc(size_t size)
{
	return malloc(size);
}


static void
smb_free(void* p)
{
	free(p);
}


// SP 800-108 KDF in counter mode with HMAC-SHA256, output 128 bits.
// Used for SMB 3.x key derivation (signing, encryption later).
static void
sp800_108_kdf(const uint8 key[16], const char* label, size_t labelLength,
	const char* context, size_t contextLength, uint8 out[16])
{
	// K(i) = HMAC-SHA256(key, i32be(counter) || label || 0x00 || context || L32be)
	uint8 input[4 + 32 + 1 + 32 + 4];
	input[0] = 0;
	input[1] = 0;
	input[2] = 0;
	input[3] = 1;
	memcpy(input + 4, label, labelLength);
	size_t pos = 4 + labelLength;
	input[pos++] = 0;
	memcpy(input + pos, context, contextLength);
	pos += contextLength;
	input[pos++] = 0;
	input[pos++] = 0;
	input[pos++] = 0;
	input[pos++] = 128;
	uint8 mac[32];
	hmac_sha256(key, 16, input, pos, mac);
	memcpy(out, mac, 16);
}


SMBSession::SMBSession()
	:
	fSocket(-1),
	fDialect(0),
	fMessageID(0),
	fSessionID(0),
	fTreeID(0),
	fSigningRequired(false),
	fSigningActive(false),
	fMaxReadSize(65536),
	fMaxWriteSize(65536),
	fMaxTransactSize(65536),
	fSendBuffer(NULL),
	fSendLength(0),
	fReceiveBuffer(NULL),
	fReceiveLength(0),
	fLastStatus(0)
{
	memset(fSessionKey, 0, sizeof(fSessionKey));
	memset(fSigningKey, 0, sizeof(fSigningKey));
	fSendBuffer = (uint8*)smb_alloc(kBufferSize);
	fReceiveBuffer = (uint8*)smb_alloc(kBufferSize);
}


SMBSession::~SMBSession()
{
	Disconnect();
	smb_free(fSendBuffer);
	smb_free(fReceiveBuffer);
}


void
SMBSession::Disconnect()
{
	if (fSocket >= 0) {
		close(fSocket);
		fSocket = -1;
	}
	fSessionID = 0;
	fTreeID = 0;
	fSigningActive = false;
	// key material must not linger in memory past the session's end
	secure_zero(fSessionKey, sizeof(fSessionKey));
	secure_zero(fSigningKey, sizeof(fSigningKey));
}


status_t
SMBSession::_WriteFull(const uint8* buffer, size_t size)
{
	size_t sent = 0;
	while (sent < size) {
		ssize_t result = send(fSocket, (const char*)buffer + sent, size - sent, 0);
		if (result <= 0)
			return B_ERROR;
		sent += result;
	}
	return B_OK;
}


status_t
SMBSession::_ReadFull(uint8* buffer, size_t size)
{
	size_t received = 0;
	while (received < size) {
		ssize_t result = recv(fSocket, (char*)buffer + received, size - received, 0);
		if (result == 0)
			return B_ERROR;
			// orderly shutdown
		if (result < 0)
			return B_ERROR;
		received += result;
	}
	return B_OK;
}


/*!	SMB2 over TCP uses Direct TCP transport (MS-SMB2 3.1.4.1): a four byte
	NetBIOS-style framing header, first byte zero, then 24 bit big-endian
	length.
*/
status_t
SMBSession::_SendMessage()
{
	uint8 framing[4];
	framing[0] = 0;
	framing[1] = (fSendLength >> 16) & 0xff;
	framing[2] = (fSendLength >> 8) & 0xff;
	framing[3] = fSendLength & 0xff;
	if (_WriteFull(framing, 4) != B_OK)
		return B_ERROR;
	return _WriteFull(fSendBuffer, fSendLength);
}


status_t
SMBSession::_ReceiveMessage()
{
	uint8 framing[4];
	if (_ReadFull(framing, 4) != B_OK)
		return B_ERROR;
	size_t size = (framing[1] << 16) | (framing[2] << 8) | framing[3];
	if (size < SMB2_HEADER_SIZE || size > kBufferSize)
		return B_ERROR;
	if (_ReadFull(fReceiveBuffer, size) != B_OK)
		return B_ERROR;
	fReceiveLength = size;
	return B_OK;
}


/*!	Fills in the 64 byte SMB2 header at the start of the send buffer.
	MS-SMB2 2.2.1.2.
*/
void
SMBSession::_PrepareHeader(uint16 command, uint32 flags)
{
	memset(fSendBuffer, 0, SMB2_HEADER_SIZE);
	put_le32(fSendBuffer, SMB2_PROTOCOL_ID);
	put_le16(fSendBuffer + 4, SMB2_HEADER_SIZE);
		// structure size
	put_le16(fSendBuffer + 6, 0);
		// credit charge: 0 means 1 effectively for small ops
	put_le32(fSendBuffer + 8, 0);
		// channel sequence / reserved (4 bytes total)
	put_le16(fSendBuffer + 12, command);
	put_le16(fSendBuffer + 14, 1);
		// credits requested
	put_le32(fSendBuffer + 16, flags);
	put_le32(fSendBuffer + 20, 0);
		// next command (no compounding)
	put_le64(fSendBuffer + 24, fMessageID);
	put_le32(fSendBuffer + 32, 0);
		// reserved / async id low
	put_le32(fSendBuffer + 36, fTreeID);
	put_le64(fSendBuffer + 40, fSessionID);
	// signature: zeroed unless signing
}


/*!	Signs the message in fSendBuffer (length fSendLength). MS-SMB2 3.1.4.2:
	the signature covers header+body with the signature field zeroed.
	SMB 2.x: HMAC-SHA256 with the session key, first 16 bytes.
	SMB 3.x: AES-128-CMAC with the derived signing key.
*/
void
SMBSession::_SignIfNeeded()
{
	put_le32(fSendBuffer + 16, get_le32(fSendBuffer + 16) | SMB2_FLAGS_SIGNED);
	memset(fSendBuffer + 48, 0, 16);
	if (fDialect >= SMB2_DIALECT_30) {
		aes_cmac_context cmac;
		aes_cmac_init(cmac, fSigningKey);
		aes_cmac_update(cmac, fSendBuffer, fSendLength);
		uint8 mac[16];
		aes_cmac_final(cmac, mac);
		memcpy(fSendBuffer + 48, mac, 16);
	} else {
		uint8 mac[32];
		hmac_sha256(fSessionKey, 16, fSendBuffer, fSendLength, mac);
		memcpy(fSendBuffer + 48, mac, 16);
	}
}

/*!	MS-SMB2 3.1.5.1: when the request was signed, the matching response
	must carry a valid signature over the exact bytes received, computed
	with the signature field zeroed. A mismatch means the peer is not who
	established this session (or the message was tampered with) and the
	connection cannot be trusted further.
	Returns B_OK when the signature is valid or verification does not
	apply, B_ERROR when it fails.
*/
status_t
SMBSession::_VerifyResponseSignature()
{
	if (fReceiveLength < SMB2_HEADER_SIZE)
		return B_ERROR;
	if ((get_le32(fReceiveBuffer + 16) & SMB2_FLAGS_SIGNED) == 0)
		return B_ERROR;
		// a signed request must be answered with a signed response

	uint8 received[16];
	memcpy(received, fReceiveBuffer + 48, 16);
	memset(fReceiveBuffer + 48, 0, 16);

	uint8 mac[32];
	if (fDialect >= SMB2_DIALECT_30) {
		aes_cmac_context cmac;
		aes_cmac_init(cmac, fSigningKey);
		aes_cmac_update(cmac, fReceiveBuffer, fReceiveLength);
		aes_cmac_final(cmac, mac);
	} else {
		hmac_sha256(fSessionKey, 16, fReceiveBuffer, fReceiveLength, mac);
	}
	// constant time comparison: the signature is security-critical
	uint8 diff = 0;
	for (int i = 0; i < 16; i++)
		diff |= received[i] ^ mac[i];
	secure_zero(mac, sizeof(mac));
	if (diff != 0) {
		SMBDEBUG("smbfs: response signature mismatch, dropping connection\n");
		return B_ERROR;
	}
	return B_OK;
}


/*!	Sends the prepared message body at fSendBuffer+64 (length bodyLength)
	and receives the response. The response header status is returned in
	fLastStatus; B_OK means a response arrived (even a failing one).
*/
status_t
SMBSession::_SendAndReceive(uint16 command, size_t bodyLength, bool sign,
	uint32 extraHeaderFlags)
{
	_PrepareHeader(command, extraHeaderFlags);
	fSendLength = SMB2_HEADER_SIZE + bodyLength;
	if (sign)
		_SignIfNeeded();

	uint64 messageID = fMessageID;
	if (_SendMessage() != B_OK)
		return B_ERROR;
	fMessageID++;

	// read replies until the one answering this message arrives;
	// STATUS_PENDING interim responses share the message id but must
	// be waited through (Windows sends them for slow creates/writes)
	for (;;) {
		if (_ReceiveMessage() != B_OK)
			return B_ERROR;
		if (get_le32(fReceiveBuffer) != SMB2_PROTOCOL_ID)
			return B_ERROR;
		if (get_le64(fReceiveBuffer + 24) != messageID)
			return B_ERROR;
			// single in-flight message per session; a mismatched id
			// means the exchange is broken beyond recovery
		if (sign && _VerifySignature() != B_OK) {
			SMBDEBUG("response signature verification failed\n");
			return B_ERROR;
				// the session can no longer be trusted: an on-path
				// attacker could otherwise rewrite file contents and
				// metadata the kernel acts on
		}
		fLastStatus = get_le32(fReceiveBuffer + 8);
		if (fLastStatus != NT_STATUS_PENDING)
			break;
	}
	if (sign && _VerifyResponseSignature() != B_OK)
		return B_ERROR;
	return B_OK;
}


/*!	Verifies the signature of the response in fReceiveBuffer. MS-SMB2
	3.1.5.1: the signature covers header+body with the signature field
	zeroed, using the same algorithm as for outgoing messages.
*/
status_t
SMBSession::_VerifySignature()
{
	if ((get_le32(fReceiveBuffer + 16) & SMB2_FLAGS_SIGNED) == 0)
		return B_ERROR;
		// a response to a signed request must itself be signed

	uint8 received[16];
	memcpy(received, fReceiveBuffer + 48, 16);
	memset(fReceiveBuffer + 48, 0, 16);
	uint8 mac[16];
	if (fDialect >= SMB2_DIALECT_30) {
		aes_cmac_context cmac;
		aes_cmac_init(cmac, fSigningKey);
		aes_cmac_update(cmac, fReceiveBuffer, fReceiveLength);
		aes_cmac_final(cmac, mac);
	} else {
		uint8 mac32[32];
		hmac_sha256(fSessionKey, 16, fReceiveBuffer, fReceiveLength, mac32);
		memcpy(mac, mac32, 16);
	}
	memcpy(fReceiveBuffer + 48, received, 16);

	// compare in a way that does not depend on where the bytes differ
	uint8 diff = 0;
	for (int i = 0; i < 16; i++)
		diff |= received[i] ^ mac[i];
	return diff == 0 ? B_OK : B_ERROR;
}


status_t
SMBSession::Connect(const sockaddr* address, size_t addressLength,
	const char* user, const char* domain, const char* password)
{
	if (fSendBuffer == NULL || fReceiveBuffer == NULL)
		return B_NO_MEMORY;

	fSocket = socket(address->sa_family, SOCK_STREAM, IPPROTO_TCP);
	if (fSocket < 0) {
		SMBDEBUG("tcp socket failed: errno %d\n", errno);
		return B_ERROR;
	}
	SMBDEBUG("tcp socket=%d, connecting to %d.%d.%d.%d port %d family %d len %d\n",
		fSocket, (int)(uint8)((const sockaddr_in*)address)->sin_addr.s_addr,
		(int)(uint8)(((const sockaddr_in*)address)->sin_addr.s_addr >> 8),
		(int)(uint8)(((const sockaddr_in*)address)->sin_addr.s_addr >> 16),
		(int)(uint8)(((const sockaddr_in*)address)->sin_addr.s_addr >> 24),
		(int)ntohs(((const sockaddr_in*)address)->sin_port),
		(int)address->sa_family, (int)addressLength);
	int connResult = connect(fSocket, address, addressLength);
	if (connResult != 0) {
		SMBDEBUG("tcp connect failed: %d errno %d\n", connResult, errno);
		Disconnect();
		return B_ERROR;
	}
	SMBDEBUG("tcp connect ok\n");

	status_t status = _Negotiate();
	SMBDEBUG("negotiate: %lx\n", (long)status);
	if (status == B_OK)
		status = _SessionSetup(user, domain, password);
	SMBDEBUG("sessionsetup: %lx\n", (long)status);
	if (status != B_OK)
		Disconnect();
	return status;
}


status_t
SMBSession::_Negotiate()
{
	// MS-SMB2 2.2.3: structure size 36, then dialect array.
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 64);
	put_le16(body, 36);
	put_le16(body + 2, 4);
		// dialect count
	put_le16(body + 4, 1);
		// security mode: signing enabled (not required by us)
	put_le16(body + 6, 0);
		// reserved
	put_le32(body + 8, 0);
		// capabilities: none (no DFS, no leasing in v1)
	put_le32(body + 12, 0);
		// client guid: zero
	size_t pos = 36;
	put_le16(body + pos, SMB2_DIALECT_202);
	pos += 2;
	put_le16(body + pos, SMB2_DIALECT_21);
	pos += 2;
	put_le16(body + pos, SMB2_DIALECT_30);
	pos += 2;
	put_le16(body + pos, SMB2_DIALECT_302);
	pos += 2;

	// negotiation happens before signing is set up: never signed
	status_t status = _SendAndReceive(SMB2_NEGOTIATE, pos, false);
	SMBDEBUG("neg sendrecv: %lx status %lx\n", (long)status, (long)fLastStatus);
	if (status != B_OK)
		return status;
	if (fLastStatus != NT_STATUS_SUCCESS)
		return B_ERROR;

	if (fReceiveLength < SMB2_HEADER_SIZE + 40)
		return B_ERROR;
		// a short reply must not be parsed from stale buffer contents
	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 65)
		return B_ERROR;
	fDialect = get_le16(response + 4);
	uint16 securityMode = get_le16(response + 2);
	fSigningRequired = (securityMode & SMB2_NEGOTIATE_SIGNING_REQUIRED) != 0;
	fMaxTransactSize = get_le32(response + 28);
	fMaxReadSize = get_le32(response + 32);
	fMaxWriteSize = get_le32(response + 36);
	if (fMaxReadSize == 0 || fMaxReadSize > 1048576)
		fMaxReadSize = 65536;
	if (fMaxWriteSize == 0 || fMaxWriteSize > 1048576)
		fMaxWriteSize = 65536;

	// clamp to what fits our buffers (kBufferSize - headers - margin),
	// but never above 64 KiB: this client sends CreditCharge 0, and
	// multi-credit servers must reject any read or write asking for more
	// than one credit (65536 bytes) with STATUS_INVALID_PARAMETER
	// (MS-SMB2 3.3.5.2.5)
	uint32 bufferLimit = kBufferSize - SMB2_HEADER_SIZE - 256;
	if (bufferLimit > 65536)
		bufferLimit = 65536;
	if (fMaxReadSize > bufferLimit)
		fMaxReadSize = bufferLimit;
	if (fMaxWriteSize > bufferLimit)
		fMaxWriteSize = bufferLimit;
	return B_OK;
}


status_t
SMBSession::_SessionSetup(const char* user, const char* domain,
	const char* password)
{
	// round 1: NTLM negotiate inside the session setup security blob
	uint8 ntlmMessage[NTLM_MAX_AUTHENTICATE_SIZE];
		// exactly sized for the largest possible type 3 message
	size_t ntlmLength = 0;
	status_t status = ntlm_build_negotiate(ntlmMessage, sizeof(ntlmMessage),
		ntlmLength);
	if (status != B_OK)
		return status;
	// the first token goes inside an SPNEGO NegTokenInit (RFC 4178)
	uint8 blob[2048];
	size_t blobLength = 0;
	status = spnego_wrap_init(ntlmMessage, ntlmLength, blob, sizeof(blob),
		blobLength);
	if (status != B_OK)
		return status;

	uint8 clientNonce[8];
	// MS-NLMP requires an unpredictable 8 byte random nonce: a
	// predictable one lets a rogue server precompute responses
	smb_random_bytes(clientNonce, sizeof(clientNonce));

	uint8 exportedSessionKey[16];
	NTLMChallenge challenge;
	memset(&challenge, 0, sizeof(challenge));

	for (int round = 0; round < 4; round++) {
		uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
		memset(body, 0, 24);
		put_le16(body, 25);
			// structure size
		body[2] = 0;
			// flags
		body[3] = 1;
			// security mode: signing enabled
		put_le32(body + 4, 0);
			// capabilities
		put_le32(body + 8, 0);
			// channel
		put_le16(body + 12, SMB2_HEADER_SIZE + 24);
			// security buffer offset from the start of the smb2 header
		put_le16(body + 14, (uint16)blobLength);
			// security buffer length
		put_le64(body + 16, 0);
			// previous session id
		memcpy(body + 24, blob, blobLength);

		// the first session setup is unsigned; later ones are signed once
		// the session key exists
		bool sign = fSigningActive;

		status = _SendAndReceive(SMB2_SESSION_SETUP, 24 + blobLength, sign);
		SMBDEBUG("setup round %d sendrecv: %lx status %lx\n", round, (long)status, (long)fLastStatus);
		if (status != B_OK)
			return status;

		// session id lives in the response header; it is a 64 bit field
		// and windows servers routinely hand out values with high bits set
		fSessionID = get_le64(fReceiveBuffer + 40);

		if (fLastStatus != NT_STATUS_SUCCESS
			&& fLastStatus != NT_STATUS_MORE_PROCESSING_REQUIRED) {
			return B_ERROR;
		}

		if (fLastStatus == NT_STATUS_SUCCESS) {
			// authenticated: derive signing key. the final blob is a
			// formality (spnego accept-completed) and not needed.
			memcpy(fSessionKey, exportedSessionKey, 16);
			if (fDialect >= SMB2_DIALECT_30) {
				// SMB 3.x: signing key via KDF (MS-SMB2 3.1.4.2)
				// MS-SMB2 3.1.4.2: the label and the context both include
			// their terminating NUL character in the KDF input
			sp800_108_kdf(fSessionKey, "SMB2AESCMAC", sizeof("SMB2AESCMAC"),
				"SmbSign", sizeof("SmbSign"), fSigningKey);
			} else {
				// SMB 2.x: the session key itself, padded to 16 bytes
				memcpy(fSigningKey, fSessionKey, 16);
			}
			fSigningActive = true;
			return B_OK;
		}

		if (fReceiveLength < SMB2_HEADER_SIZE + 8)
			return B_ERROR;
		const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
		uint16 responseBlobOffset = get_le16(response + 4);
		uint16 responseBlobLength = get_le16(response + 6);
		if ((size_t)responseBlobOffset > fReceiveLength
			|| (size_t)responseBlobLength > fReceiveLength - responseBlobOffset
			|| responseBlobLength < 12)
			return B_ERROR;

		// MORE_PROCESSING_REQUIRED: the security blob is an SPNEGO
		// NegTokenResp carrying the NTLM challenge
		const uint8* ntlmToken = NULL;
		size_t ntlmTokenLength = 0;
		status = spnego_extract_ntlm(fReceiveBuffer + responseBlobOffset,
			responseBlobLength, ntlmToken, ntlmTokenLength);
		if (status != B_OK)
			return status;
		status = ntlm_parse_challenge(ntlmToken, ntlmTokenLength, challenge);
		if (status != B_OK)
			return status;
		status = ntlm_build_authenticate(challenge, user, domain, password,
			clientNonce, ntlmMessage, sizeof(ntlmMessage), ntlmLength,
			exportedSessionKey);
		if (status != B_OK)
			return status;
		// the answer goes back inside a NegTokenResp
		status = spnego_wrap_response(ntlmMessage, ntlmLength, blob,
			sizeof(blob), blobLength);
		if (status != B_OK)
			return status;
		// loop sends it
	}
	return B_ERROR;
}
