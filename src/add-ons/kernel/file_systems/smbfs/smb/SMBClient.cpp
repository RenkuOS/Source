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
#	include <sys/time.h>
#	include <unistd.h>
#else
#	include <arpa/inet.h>
#	include <errno.h>
#	include <netdb.h>
#	include <sys/time.h>
#	include <unistd.h>
#	include <OS.h>
#endif

#ifdef SMB_HOST_TEST
#	include <time.h>
#	include <errno.h>
static inline bigtime_t
smb_system_time()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (bigtime_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
#	define smb_snooze(usecs) usleep((useconds_t)(usecs))
#else
#	define smb_system_time system_time
#	define smb_snooze snooze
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
	// The same signal that interrupts the receive interrupts a waiting
	// send just the same -- a full write is larger than the send buffer,
	// so sends do wait. An interrupted send consumes no byte beyond what
	// the return value reports, so the retry is exact and the stream
	// stays in step; without it one Ctrl-C in any program using the
	// mount would tear the session down for everyone.
	bigtime_t deadline = smb_system_time() + 60000000;
	size_t sent = 0;
	while (sent < size) {
		ssize_t result = send(fSocket, (const char*)buffer + sent, size - sent, 0);
		if (result < 0) {
			if (errno == B_INTERRUPTED && smb_system_time() < deadline) {
				smb_snooze(1000);
				continue;
			}
			return B_ERROR;
		}
		if (result == 0)
			return B_ERROR;
		sent += result;
	}
	return B_OK;
}


status_t
SMBSession::_ReadFull(uint8* buffer, size_t size)
{
	// A signal delivered to the thread doing the io (say Ctrl-C in one
	// program using the mount) interrupts the wait without consuming a
	// byte, so the stream is still in step and the read can simply be
	// retried. The retry must not spin: the pending signal re-interrupts
	// every further wait until the thread returns to userland, which the
	// io prevents. Cap the retries at the receive timeout overall, and
	// snooze between them -- even a cut-short snooze reschedules, keeping
	// the wait from burning the cpu. Interrupting this io in the first
	// place is unavoidable at this level: the tcp layer hardwires
	// B_CAN_INTERRUPT into its receive wait, so an uninterruptible wait
	// is not available to a socket consumer.
	bigtime_t deadline = smb_system_time() + 60000000;
	size_t received = 0;
	while (received < size) {
		ssize_t result = recv(fSocket, (char*)buffer + received, size - received, 0);
		if (result == 0)
			return B_ERROR;
			// orderly shutdown
		if (result < 0) {
			if (errno == B_INTERRUPTED && smb_system_time() < deadline) {
				smb_snooze(1000);
				continue;
			}
			return B_ERROR;
		}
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

/*!	Sends the prepared message body at fSendBuffer+64 (length bodyLength)
	and receives the response. The response header status is returned in
	fLastStatus; B_OK means a response arrived (even a failing one).
*/
status_t
SMBSession::_SendAndReceive(uint16 command, size_t bodyLength, bool sign,
	uint32 extraHeaderFlags, size_t minResponseBody)
{
	_PrepareHeader(command, extraHeaderFlags);
	fSendLength = SMB2_HEADER_SIZE + bodyLength;
	if (sign)
		_SignIfNeeded();

	uint64 messageID = fMessageID;
	if (_SendMessage() != B_OK) {
		// a partial write leaves the stream desynchronised: the server
		// would interpret the next bytes as the rest of this message.
		// The session cannot continue on this connection.
		Disconnect();
		return B_ERROR;
	}
	fMessageID++;

	// read replies until the one answering this message arrives;
	// STATUS_PENDING interim responses share the message id but must
	// be waited through (Windows sends them for slow creates/writes).
	// Waited through, but not forever: a server that answers PENDING
	// every time just before the receive timeout would otherwise pin
	// every io on the volume for good.
	bigtime_t pendingDeadline = smb_system_time() + 300000000;
	for (;;) {
		if (_ReceiveMessage() != B_OK) {
			// covers the receive timeout firing on a vanished server as
			// well as connection resets: a failed receive leaves the
			// framing in an unknown state, so the stream is unusable.
			// Tearing the session down makes every caller fail fast
			// instead of hanging on a dead connection.
			Disconnect();
			return B_ERROR;
		}
		if (get_le32(fReceiveBuffer) != SMB2_PROTOCOL_ID) {
			Disconnect();
			return B_ERROR;
		}
		if (get_le64(fReceiveBuffer + 24) != messageID) {
			// single in-flight message per session; a mismatched id
			// means the exchange is broken beyond recovery
			Disconnect();
			return B_ERROR;
		}
		fLastStatus = get_le32(fReceiveBuffer + 8);
		// interim responses share the message id but are not signed
		// (MS-SMB2 3.3.4.2), and the client must not check them
		// (3.2.5.1.3): they are consumed by the pending wait here, and
		// only the final response below is verified
		if (fLastStatus == NT_STATUS_PENDING) {
			if (smb_system_time() < pendingDeadline)
				continue;
			// five minutes of interim responses is generous even for
			// oplock breaks and offline-file recalls; past that the
			// server is as good as dead, so treat it that way
			Disconnect();
			return B_ERROR;
		}
		if (sign && _VerifySignature() != B_OK) {
			SMBDEBUG("response signature verification failed\n");
			// the session can no longer be trusted: an on-path attacker
			// could otherwise rewrite file contents and metadata the
			// kernel acts on. MS-SMB2 3.1.5.1 requires dropping the
			// connection on a verification failure.
			Disconnect();
			return B_ERROR;
		}
		break;
	}
	// error responses carry the short error body (MS-SMB2 2.2.2: nine
	// bytes regardless of the command), not the command-specific success
	// structure - end-of-file on a read is the common case. enforcing
	// the success size on them would reject every such reply and tear
	// down a healthy session, so only success-bearer statuses are held
	// to the command minimum.
	bool errorBearer = fLastStatus != NT_STATUS_SUCCESS
		&& fLastStatus != NT_STATUS_MORE_PROCESSING_REQUIRED;
		// MORE_PROCESSING_REQUIRED is answered with the command's own
		// structure (the security blob rides in it), everything else
		// failing uses the error body
	size_t need = errorBearer ? 9 : minResponseBody;
	if (fReceiveLength < SMB2_HEADER_SIZE + need) {
		// a short final reply would be parsed from what previous
		// messages left in the buffer, so it cannot be trusted; the
		// exchange state is unknowable and the connection is dropped
		Disconnect();
		return B_ERROR;
	}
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

	// a second Connect() on the same object starts a new exchange, and
	// the id continuity a continued counter would imply does not exist
	fMessageID = 0;

	fSocket = socket(address->sa_family, SOCK_STREAM, IPPROTO_TCP);
	if (fSocket < 0) {
		SMBDEBUG("tcp socket failed: errno %d\n", errno);
		return B_ERROR;
	}

	// a server that vanishes mid-session must not block every caller of
	// the mount forever: bound each receive, and treat a broken receive
	// as fatal to the session (see _SendAndReceive). The timeout is long
	// because it is a dead-server backstop, not an operation timeout:
	// slow-but-alive servers answer bytes well within it.
	struct timeval ioTimeout;
	ioTimeout.tv_sec = 60;
	ioTimeout.tv_usec = 0;
	if (setsockopt(fSocket, SOL_SOCKET, SO_RCVTIMEO, &ioTimeout,
			sizeof(ioTimeout)) != 0)
		SMBDEBUG("warning: setting SO_RCVTIMEO failed: errno %d\n", errno);
	// the same backstop is needed on the sending side: a full message
	// with a 64 KiB write body exceeds the default send buffer, so a
	// send() right when the network goes away would otherwise block
	// forever with the volume lock held -- the very hang this bounds.
	if (setsockopt(fSocket, SOL_SOCKET, SO_SNDTIMEO, &ioTimeout,
			sizeof(ioTimeout)) != 0)
		SMBDEBUG("warning: setting SO_SNDTIMEO failed: errno %d\n", errno);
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
	status_t status = _SendAndReceive(SMB2_NEGOTIATE, pos, false, 0, 40);
	SMBDEBUG("neg sendrecv: %lx status %lx\n", (long)status, (long)fLastStatus);
	if (status != B_OK)
		return status;
	if (fLastStatus != NT_STATUS_SUCCESS)
		return B_ERROR;

	// the fixed part of the reply is validated by the minimum length
	// _SendAndReceive() already enforced
	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 65)
		return B_ERROR;
	fDialect = get_le16(response + 4);
	if (fDialect != SMB2_DIALECT_202 && fDialect != SMB2_DIALECT_21
		&& fDialect != SMB2_DIALECT_30 && fDialect != SMB2_DIALECT_302) {
		// only the four offered dialects can be selected; anything else
		// is a broken or malicious reply and must not drive the crypto
		// version decisions below
		return B_ERROR;
	}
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
	memset(exportedSessionKey, 0, sizeof(exportedSessionKey));
	NTLMChallenge challenge;
	memset(&challenge, 0, sizeof(challenge));
	bool authenticateSent = false;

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

		status = _SendAndReceive(SMB2_SESSION_SETUP, 24 + blobLength, sign,
			0, 8);
		SMBDEBUG("setup round %d sendrecv: %lx status %lx\n", round, (long)status, (long)fLastStatus);
		if (status != B_OK)
			break;

		// session id lives in the response header; it is a 64 bit field
		// and windows servers routinely hand out values with high bits set
		fSessionID = get_le64(fReceiveBuffer + 40);

		if (fLastStatus != NT_STATUS_SUCCESS
			&& fLastStatus != NT_STATUS_MORE_PROCESSING_REQUIRED) {
			return B_ERROR;
		}

		if (fLastStatus == NT_STATUS_SUCCESS) {
			if (!authenticateSent) {
				// a server that accepts the session before the
				// authenticate message ran has authenticated nothing:
				// the exported session key would be whatever is on the
				// stack, and Connect() would succeed without a login.
				// Treat it as the protocol violation it is.
				secure_zero(exportedSessionKey, sizeof(exportedSessionKey));
				secure_zero(ntlmMessage, sizeof(ntlmMessage));
				secure_zero(blob, sizeof(blob));
				return B_ERROR;
			}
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
			secure_zero(exportedSessionKey, sizeof(exportedSessionKey));
			secure_zero(ntlmMessage, sizeof(ntlmMessage));
			secure_zero(blob, sizeof(blob));
			return B_OK;
		}

		if (fReceiveLength < SMB2_HEADER_SIZE + 8)
			break;
		const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
		uint16 responseBlobOffset = get_le16(response + 4);
		uint16 responseBlobLength = get_le16(response + 6);
		if ((size_t)responseBlobOffset > fReceiveLength
			|| (size_t)responseBlobLength > fReceiveLength - responseBlobOffset
			|| responseBlobLength < 12)
			break;

		// MORE_PROCESSING_REQUIRED: the security blob is an SPNEGO
		// NegTokenResp carrying the NTLM challenge
		const uint8* ntlmToken = NULL;
		size_t ntlmTokenLength = 0;
		status = spnego_extract_ntlm(fReceiveBuffer + responseBlobOffset,
			responseBlobLength, ntlmToken, ntlmTokenLength);
		if (status != B_OK)
			break;
		status = ntlm_parse_challenge(ntlmToken, ntlmTokenLength, challenge);
		if (status != B_OK)
			break;
		status = ntlm_build_authenticate(challenge, user, domain, password,
			clientNonce, ntlmMessage, sizeof(ntlmMessage), ntlmLength,
			exportedSessionKey);
		if (status != B_OK)
			break;
		authenticateSent = true;
		// the answer goes back inside a NegTokenResp
		status = spnego_wrap_response(ntlmMessage, ntlmLength, blob,
			sizeof(blob), blobLength);
		if (status != B_OK)
			break;
		// loop sends it
	}
	secure_zero(exportedSessionKey, sizeof(exportedSessionKey));
	secure_zero(ntlmMessage, sizeof(ntlmMessage));
	secure_zero(blob, sizeof(blob));
	return B_ERROR;
}


status_t
SMBSession::TreeConnect(const char* share)
{
	// path: \\server\share in UTF-16. The server part is ignored by most
	// servers; use a placeholder. The structural backslashes are wire
	// format, so they cannot go through _PathToUTF16 - that conversion is
	// strict about input names and refuses backslashes, correctly, since
	// a backslash in a user-supplied name cannot be represented over SMB.
	// Only the share name itself is user input and converted strictly;
	// the \\x\ prefix is encoded directly.
	uint8 name16[512];
	size_t nameLength = 0;
	status_t pathStatus = _PathToUTF16(share, name16, sizeof(name16),
		nameLength);
	if (pathStatus != B_OK)
		return pathStatus;
	if (nameLength + 8 > sizeof(name16))
		return B_NAME_TOO_LONG;
	memmove(name16 + 8, name16, nameLength);
	static const uint8 prefix[8] = { '\\', 0, '\\', 0, 'x', 0, '\\', 0 };
	memcpy(name16, prefix, 8);

	uint8* path16 = name16;
	size_t pathLength = nameLength + 8;

	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 8);
	put_le16(body, 9);
	put_le16(body + 2, 0);
		// flags: none (3.1.1 cluster bits unused)
	put_le16(body + 4, SMB2_HEADER_SIZE + 8);
		// path offset from start of the smb2 header
	put_le16(body + 6, pathLength);
	memcpy(body + 8, path16, pathLength);

	uint32 savedTreeID = fTreeID;
	fTreeID = 0;
		// tree connect goes to tree id 0 (MS-SMB2 3.2.4.3)
	status_t status = _SendAndReceive(SMB2_TREE_CONNECT, 8 + pathLength,
		fSigningActive, 0, 16);
	if (status != B_OK) {
		fTreeID = savedTreeID;
		return status;
	}
	uint32 newTreeID = get_le32(fReceiveBuffer + 36);
	SMBDEBUG("treeconnect sendrecv: %x status %lx treeid %lx\n",
		(int)status, (long)fLastStatus, (long)newTreeID);
	if (fLastStatus != NT_STATUS_SUCCESS) {
		fTreeID = savedTreeID;
		return B_ERROR;
	}

	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	SMBDEBUG("treeconnect resp structsize %x sharetype %x\n",
		(int)get_le16(response), (int)response[2]);
	if (get_le16(response) != 16) {
		fTreeID = savedTreeID;
		return B_ERROR;
	}
	if (response[2] != SMB2_TREE_CONNECT_FLAG_SHARE_TYPE_DISK) {
		fTreeID = savedTreeID;
		return B_ERROR;
		// only disk shares are mountable
	}
	fTreeID = newTreeID;
	return B_OK;
}


status_t
SMBSession::TreeDisconnect()
{
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	put_le16(body, 4);
	put_le16(body + 2, 0);
	status_t status = _SendAndReceive(SMB2_TREE_DISCONNECT, 4, fSigningActive, 0, 4);
	fTreeID = 0;
	return status;
}


status_t
SMBSession::Echo()
{
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	put_le16(body, 4);
	put_le16(body + 2, 0);
	status_t status = _SendAndReceive(SMB2_ECHO, 4, fSigningActive, 0, 4);
	if (status != B_OK)
		return status;
	return fLastStatus == NT_STATUS_SUCCESS ? B_OK : B_ERROR;
}


/*!	UTF-8 path to UTF-16LE with backslash separators. ASCII and Latin-1
	convert exactly; multi-byte UTF-8 sequences are converted properly,
	including characters outside the basic multilingual plane, which
	become surrogate pairs. Returns B_NAME_TOO_LONG when the input does
	not fit: a truncated path would reach the server as the prefix of
	the intended one, so open/rename/delete could act on the wrong file.
*/
status_t
SMBSession::_PathToUTF16(const char* path, uint8* out, size_t size,
	size_t& outLength)
{
	size_t count = 0;
	while (*path != 0) {
		uint32 cp;
		uint8 c = (uint8)*path++;
		if (c < 0x80) {
			cp = c;
		} else if ((c & 0xe0) == 0xc0 && (path[0] & 0xc0) == 0x80) {
			cp = ((c & 0x1f) << 6) | (path[0] & 0x3f);
			path++;
		} else if ((c & 0xf0) == 0xe0 && (path[0] & 0xc0) == 0x80
			&& (path[1] & 0xc0) == 0x80) {
			cp = ((c & 0x0f) << 12) | ((path[0] & 0x3f) << 6) | (path[1] & 0x3f);
			path += 2;
		} else if ((c & 0xf8) == 0xf0 && (path[0] & 0xc0) == 0x80
			&& (path[1] & 0xc0) == 0x80 && (path[2] & 0xc0) == 0x80) {
			cp = ((c & 0x07) << 18) | ((path[0] & 0x3f) << 12)
				| ((path[1] & 0x3f) << 6) | (path[2] & 0x3f);
			path += 3;
		} else {
			cp = c;
				// pass through; lossy but harmless for exotic input
		}
		if (cp == '\\')
			return B_BAD_DATA;
			// a backslash in the input would pass through unchanged and
			// become a path separator on the server: the name cannot be
			// represented over SMB, so refuse it rather than resolve the
			// wrong object
		if (cp == '/')
			cp = '\\';
		if (cp > 0xffff) {
			// encode as a surrogate pair
			if (count + 4 > size)
				return B_NAME_TOO_LONG;
			uint32 v = cp - 0x10000;
			uint16 high = 0xd800 + (v >> 10);
			uint16 low = 0xdc00 + (v & 0x3ff);
			out[count++] = high & 0xff;
			out[count++] = (high >> 8) & 0xff;
			out[count++] = low & 0xff;
			out[count++] = (low >> 8) & 0xff;
		} else {
			if (count + 2 > size)
				return B_NAME_TOO_LONG;
			out[count++] = cp & 0xff;
			out[count++] = (cp >> 8) & 0xff;
		}
	}
	outLength = count;
	return B_OK;
}


/*!	UTF-16LE to UTF-8. Surrogate pairs are combined into their code
	point, so non-BMP characters become proper 4 byte UTF-8 sequences;
	lone surrogates become the replacement character. Returns false when
	the output did not fit whole: a truncated name is worthless because
	it cannot be opened and can collide with another truncated name.
*/
bool
SMBSession::_UTF16ToUTF8(const uint8* in, size_t byteLength, char* out,
	size_t outSize)
{
	size_t count = 0;
	for (size_t i = 0; i + 1 < byteLength; i += 2) {
		uint32 cp = in[i] | (in[i + 1] << 8);
		if (cp >= 0xd800 && cp <= 0xdbff && i + 3 < byteLength) {
			uint32 low = in[i + 2] | (in[i + 3] << 8);
			if (low >= 0xdc00 && low <= 0xdfff) {
				cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
				i += 2;
			} else {
				cp = 0xfffd;
			}
		} else if (cp >= 0xd800 && cp <= 0xdfff) {
			cp = 0xfffd;
		}
		size_t needed;
		if (cp < 0x80)
			needed = 1;
		else if (cp < 0x800)
			needed = 2;
		else if (cp < 0x10000)
			needed = 3;
		else
			needed = 4;
		if (count + needed + 1 > outSize) {
			out[count] = 0;
			return false;
		}
		if (cp < 0x80) {
			out[count++] = cp;
		} else if (cp < 0x800) {
			out[count++] = 0xc0 | (cp >> 6);
			out[count++] = 0x80 | (cp & 0x3f);
		} else if (cp < 0x10000) {
			out[count++] = 0xe0 | (cp >> 12);
			out[count++] = 0x80 | ((cp >> 6) & 0x3f);
			out[count++] = 0x80 | (cp & 0x3f);
		} else {
			out[count++] = 0xf0 | (cp >> 18);
			out[count++] = 0x80 | ((cp >> 12) & 0x3f);
			out[count++] = 0x80 | ((cp >> 6) & 0x3f);
			out[count++] = 0x80 | (cp & 0x3f);
		}
	}
	out[count] = 0;
	return true;
}


/*!	Translates the NTSTATUS of a failed CREATE into a Haiku error.
	Callers upstream rely on the distinction: probe_path() treats only
	a genuine server-side "no such file" as absence, and programs that
	probe before acting (cp, mv, mkdir -p) misbehave if every failure
	comes back as a general error.
*/
static status_t
map_nt_status(uint32 ntStatus)
{
	switch (ntStatus) {
		case NT_STATUS_OBJECT_NAME_NOT_FOUND:
		case NT_STATUS_OBJECT_PATH_NOT_FOUND:
		case NT_STATUS_NO_SUCH_FILE:
			return B_ENTRY_NOT_FOUND;
		case NT_STATUS_ACCESS_DENIED:
			return B_PERMISSION_DENIED;
		case NT_STATUS_OBJECT_NAME_COLLISION:
			return B_FILE_EXISTS;
		case NT_STATUS_FILE_IS_A_DIRECTORY:
			return B_IS_A_DIRECTORY;
		case NT_STATUS_DISK_FULL:
			// the server-side volume is full: writes must fail with the
			// posix no-space error, not a generic failure callers retry
			return B_DEVICE_FULL;
		default:
			return B_ERROR;
	}
}


/*!	MS-SMB2 2.2.13 CREATE. Opens or creates path (relative to the tree
	root; "" or "." refer to the root directory itself).
*/
status_t
SMBSession::Open(const char* path, uint32 desiredAccess,
	uint32 createDisposition, uint32 createOptions, uint32 fileAttributes,
	SMBFileID& fileID, SMBFileInfo* info)
{
	uint8 path16[1024];
	size_t pathLength = 0;
	if (path[0] != 0 && strcmp(path, ".") != 0) {
		status_t pathStatus = _PathToUTF16(path, path16, sizeof(path16),
			pathLength);
		if (pathStatus != B_OK)
			return pathStatus;
	}

	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 57);
	put_le16(body, 57);
	body[2] = 0;
		// security flags
	body[3] = SMB2_OPLOCK_LEVEL_NONE;
	put_le32(body + 4, 2);
		// impersonation level: Impersonation
	put_le64(body + 8, 0);
		// create flags (SMB1 legacy, zero)
	put_le64(body + 16, 0);
		// reserved
	put_le32(body + 24, desiredAccess);
	put_le32(body + 28, fileAttributes);
	put_le32(body + 32, SMB2_FILE_SHARE_READ | SMB2_FILE_SHARE_WRITE
		| SMB2_FILE_SHARE_DELETE);
	put_le32(body + 36, createDisposition);
	put_le32(body + 40, createOptions);
	put_le16(body + 44, SMB2_HEADER_SIZE + 56);
		// name offset, counted from the start of the smb2 header:
		// the fixed part is 56 bytes, StructureSize 57 already counts
		// the first byte of the variable-length name buffer
		// (MS-SMB2 2.2.13), so the name itself starts at 56
	put_le16(body + 46, pathLength);
	put_le32(body + 48, 0);
	put_le32(body + 52, 0);
		// no create contexts
	memcpy(body + 56, path16, pathLength);

	status_t status = _SendAndReceive(SMB2_CREATE,
		56 + (pathLength != 0 ? pathLength : 1), fSigningActive, 0, 88);
	if (status != B_OK)
		return status;
	if (fLastStatus != NT_STATUS_SUCCESS)
		return map_nt_status(fLastStatus);

	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 89)
		return B_ERROR;
	fileID.persistent = get_le64(response + 64);
	fileID.volatileID = get_le64(response + 72);
	if (info != NULL) {
		info->creationTime = get_le64(response + 8);
		info->lastAccessTime = get_le64(response + 16);
		info->lastWriteTime = get_le64(response + 24);
		info->changeTime = get_le64(response + 32);
		info->allocationSize = get_le64(response + 40);
		info->endOfFile = get_le64(response + 48);
		info->attributes = get_le32(response + 56);
		info->fileIndex = 0;
	}
	return B_OK;
}


status_t
SMBSession::Close(SMBFileID& fileID)
{
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 24);
	put_le16(body, 24);
	put_le16(body + 2, 0);
		// flags: no postquery attributes
	put_le32(body + 4, 0);
	put_le64(body + 8, fileID.persistent);
	put_le64(body + 16, fileID.volatileID);

	status_t status = _SendAndReceive(SMB2_CLOSE, 24, fSigningActive, 0, 60);
	if (status != B_OK)
		return status;
	if (fLastStatus != NT_STATUS_SUCCESS)
		return B_ERROR;
	return B_OK;
}


/*!	MS-SMB2 2.2.19 READ. One synchronous read; the caller loops for more. */
status_t
SMBSession::Read(SMBFileID& fileID, uint64 offset, void* buffer, size_t size,
	size_t& bytesRead)
{
	bytesRead = 0;
	if (size > fMaxReadSize)
		size = fMaxReadSize;

	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 49);
	put_le16(body, 49);
	body[2] = 0x50;
		// padding/response data offset hint
	put_le16(body + 3, 0);
	put_le32(body + 4, size);
	put_le64(body + 8, offset);
	put_le64(body + 16, fileID.persistent);
	put_le64(body + 24, fileID.volatileID);
	put_le32(body + 32, 0);
		// minimum count 0: any amount is fine
	put_le32(body + 36, 0);
		// channel: none
	put_le32(body + 40, 0);
		// remaining bytes: informational
	put_le16(body + 44, 0);
	put_le16(body + 46, 0);
	body[48] = 0;

	status_t status = _SendAndReceive(SMB2_READ, 49, fSigningActive, 0, 17);
	if (status != B_OK)
		return status;
	if (fLastStatus == NT_STATUS_END_OF_FILE)
		return B_OK;
		// zero bytes read
	if (fLastStatus != NT_STATUS_SUCCESS)
		return B_ERROR;

	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 17)
		return B_ERROR;
	uint8 dataOffset = response[2];
	uint32 dataLength = get_le32(response + 4);
	if ((size_t)dataOffset > fReceiveLength
		|| (size_t)dataLength > fReceiveLength - dataOffset
		|| dataLength > size)
		return B_ERROR;
	memcpy(buffer, fReceiveBuffer + dataOffset, dataLength);
	bytesRead = dataLength;
	return B_OK;
}


/*!	MS-SMB2 2.2.21 WRITE. */
status_t
SMBSession::Write(SMBFileID& fileID, uint64 offset, const void* data,
	size_t size, size_t& bytesWritten)
{
	bytesWritten = 0;
	if (size > fMaxWriteSize)
		size = fMaxWriteSize;

	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 49);
	put_le16(body, 49);
	put_le16(body + 2, SMB2_HEADER_SIZE + 48);
		// data offset from start of smb2 header: fixed part is 48 bytes
	put_le32(body + 4, size);
	put_le64(body + 8, offset);
	put_le64(body + 16, fileID.persistent);
	put_le64(body + 24, fileID.volatileID);
	put_le32(body + 32, 0);
		// channel
	put_le32(body + 36, 0);
		// remaining bytes
	put_le16(body + 40, 0);
	put_le16(body + 42, 0);
		// channel info offset/length
	memcpy(body + 48, data, size);

	status_t status = _SendAndReceive(SMB2_WRITE, 48 + size, fSigningActive, 0, 17);
	if (status != B_OK)
		return status;
	if (fLastStatus != NT_STATUS_SUCCESS)
		return B_ERROR;

	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 17)
		return B_ERROR;
	bytesWritten = get_le32(response + 4);
	if (bytesWritten > size) {
		// a count beyond what was sent is a broken or malicious reply:
		// callers advance their buffer by it, so it would corrupt their
		// arithmetic (p += n; left -= n running out of the buffer)
		bytesWritten = 0;
		return B_ERROR;
	}
	return B_OK;
		// a short write is not a failure: the caller sees the real
		// count and loops for the rest, as with short reads
}


/*!	Fills SMBFileInfo from a FileAllInformation (MS-FSCC 2.4.1) blob. */
static void
parse_file_all_info(const uint8* data, size_t length, SMBFileInfo& info)
{
	memset(&info, 0, sizeof(info));
	if (length < 72)
		return;
	info.creationTime = get_le64(data);
	info.lastAccessTime = get_le64(data + 8);
	info.lastWriteTime = get_le64(data + 16);
	info.changeTime = get_le64(data + 24);
	info.attributes = get_le32(data + 32);
	// standard information starts at 40 (after 8 reserved bytes)
	info.allocationSize = get_le64(data + 40);
	info.endOfFile = get_le64(data + 48);
	info.fileIndex = length >= 72 ? get_le64(data + 64) : 0;
}


status_t
SMBSession::QueryInfo(SMBFileID& fileID, SMBFileInfo& info)
{
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 41);
	put_le16(body, 41);
	body[2] = SMB2_0_INFO_FILE;
	body[3] = 18;
		// FileAllInformation (MS-FSCC 2.4)
	put_le32(body + 4, 512);
		// output buffer length
	put_le16(body + 8, 0);
	put_le16(body + 10, 0);
	put_le32(body + 12, 0);
	put_le32(body + 16, 0);
	put_le32(body + 20, 0);
	put_le64(body + 24, fileID.persistent);
	put_le64(body + 32, fileID.volatileID);

	status_t status = _SendAndReceive(SMB2_QUERY_INFO, 40, fSigningActive, 0, 8);
	if (status != B_OK)
		return status;
	// FileAllInformation ends with the variable-length file name, which
	// this client never uses. STATUS_BUFFER_OVERFLOW therefore still
	// means the fixed-size part is complete (MS-FSCC 2.4.1) and usable;
	// asking for the fixed-size classes instead would cost three round
	// trips for the same fields.
	if (fLastStatus != NT_STATUS_SUCCESS
		&& fLastStatus != NT_STATUS_BUFFER_OVERFLOW)
		return B_ERROR;

	const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
	if (get_le16(response) != 9)
		return B_ERROR;
	uint16 outputOffset = get_le16(response + 2);
	uint32 outputLength = get_le32(response + 4);
	if ((size_t)outputOffset > fReceiveLength
		|| (size_t)outputLength > fReceiveLength - outputOffset)
		return B_ERROR;
	if (outputLength < 72)
		return B_ERROR;
		// everything parse_file_all_info reads lives in the first
		// 72 bytes; less means the information is not there at all
	parse_file_all_info(fReceiveBuffer + outputOffset, outputLength, info);
	return B_OK;
}


status_t
SMBSession::_SetInfo(uint8 infoClass, const uint8* data, size_t dataLength,
	SMBFileID& fileID)
{
	uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
	memset(body, 0, 33);
	put_le16(body, 33);
	body[2] = SMB2_0_INFO_FILE;
	body[3] = infoClass;
	put_le32(body + 4, dataLength);
	put_le16(body + 8, SMB2_HEADER_SIZE + 32);
		// buffer offset: fixed part is 32 bytes
	put_le16(body + 10, 0);
	put_le32(body + 12, 0);
	put_le64(body + 16, fileID.persistent);
	put_le64(body + 24, fileID.volatileID);
	memcpy(body + 32, data, dataLength);

	status_t status = _SendAndReceive(SMB2_SET_INFO, 32 + dataLength,
		fSigningActive, 0, 2);
	SMBDEBUG("setinfo class %x sendrecv: %lx status %lx\n", infoClass,
		(long)status, (long)fLastStatus);
	if (status != B_OK)
		return status;
	return fLastStatus == NT_STATUS_SUCCESS ? B_OK : B_ERROR;
}


status_t
SMBSession::SetEndOfFile(SMBFileID& fileID, uint64 size)
{
	uint8 data[8];
	put_le64(data, size);
	return _SetInfo(SMB2_FILE_END_OF_FILE_INFORMATION, data, 8, fileID);
}


status_t
SMBSession::SetDispositionDelete(SMBFileID& fileID)
{
	uint8 data[1] = { 1 };
	return _SetInfo(SMB2_FILE_DISPOSITION_INFORMATION, data, 1, fileID);
}


status_t
SMBSession::SetBasicInfo(SMBFileID& fileID, const SMBFileInfo& info,
	bool setAttributes, bool setTimes)
{
	uint8 data[40];
	memset(data, 0, sizeof(data));
	if (setTimes) {
		put_le64(data, info.creationTime);
		put_le64(data + 8, info.lastAccessTime);
		put_le64(data + 16, info.lastWriteTime);
		put_le64(data + 24, info.changeTime);
	}
	put_le32(data + 32, setAttributes ? info.attributes : 0);
		// zero means "do not change" for times (0 means don't change) and
		// attributes (MS-FSCC 2.4.7)
	return _SetInfo(SMB2_FILE_BASIC_INFORMATION, data, 40, fileID);
}


status_t
SMBSession::Rename(SMBFileID& fileID, const char* newPath, bool replaceIfExists)
{
	uint8 path16[1024];
	size_t pathLength = 0;
	status_t pathStatus = _PathToUTF16(newPath, path16, sizeof(path16),
		pathLength);
	if (pathStatus != B_OK)
		return pathStatus;

	uint8 data[20 + 1024];
	memset(data, 0, 20);
	data[0] = replaceIfExists ? 1 : 0;
	// root directory handle zero: path relative to tree root
	put_le32(data + 16, pathLength);
	memcpy(data + 20, path16, pathLength);
	return _SetInfo(SMB2_FILE_RENAME_INFORMATION, data, 20 + pathLength, fileID);
}


/*!	MS-SMB2 2.2.33 QUERY_DIRECTORY with FileBothDirectoryInformation.

	Entries are fetched one per round trip with SMB2_RETURN_SINGLE_ENTRY.
	A batched response can hold more entries than the caller asked for,
	and the server-side scan position advances past all of them: without
	client-side caching the excess would never appear in the listing.
	One-entry responses are the only simple way to never lose entries.
*/
status_t
SMBSession::QueryDirectory(SMBFileID& fileID, const char* pattern,
	bool restartScan, SMBDirEntry* entries, int maxEntries, int& entriesRead,
	bool& endOfScan)
{
	entriesRead = 0;
	endOfScan = false;

	uint8 pattern16[512];
	size_t patternLength = 0;
	status_t status = _PathToUTF16(pattern != NULL ? pattern : "*",
		pattern16, sizeof(pattern16), patternLength);
	if (status != B_OK)
		return status;

	// the output length must stay within what a single credit covers:
	// this client never sets CreditCharge, so anything above 64 KiB is
	// rejected with STATUS_INVALID_PARAMETER by multi-credit servers
	// (MS-SMB2 3.3.5.2.5), and anything above MaxTransactSize by every
	// spec-conforming server (MS-SMB2 3.3.5.18)
	uint32 outputBufferLength = fMaxTransactSize;
	if (outputBufferLength > 65536)
		outputBufferLength = 65536;
	uint32 receiveCapacity = kBufferSize - SMB2_HEADER_SIZE;
	if (outputBufferLength > receiveCapacity)
		outputBufferLength = receiveCapacity;

	bool first = true;
	// a name too long for the caller's buffer is skipped, which the
	// server-side cursor still advances past: cap the round trips a
	// single call spends on them, or a server feeding nothing else
	// keeps this loop inside the volume lock indefinitely
	int iterations = 0;
	while (entriesRead < maxEntries) {
		if (++iterations > maxEntries * 2 + 16)
			break;
			// return what was gathered so far: the server cursor did
			// advance, so the caller's next call makes progress
		uint8* body = fSendBuffer + SMB2_HEADER_SIZE;
		memset(body, 0, 33);
		put_le16(body, 33);
		body[2] = SMB2_FILE_BOTH_DIRECTORY_INFORMATION;
		body[3] = SMB2_RETURN_SINGLE_ENTRY;
		if (restartScan && first)
			body[3] |= SMB2_RESTART_SCANS;
		put_le32(body + 4, 0);
			// file index: only used with SMB2_INDEX_SPECIFIED
		put_le64(body + 8, fileID.persistent);
		put_le64(body + 16, fileID.volatileID);
		put_le16(body + 24, SMB2_HEADER_SIZE + 32);
		put_le16(body + 26, patternLength);
		put_le32(body + 28, outputBufferLength);
		memcpy(body + 32, pattern16, patternLength);

		status = _SendAndReceive(SMB2_QUERY_DIRECTORY, 32 + patternLength,
			fSigningActive, 0, 8);
		if (status != B_OK)
			return status;
		first = false;
		if (fLastStatus == NT_STATUS_NO_MORE_FILES) {
			endOfScan = true;
			return B_OK;
		}
		if (fLastStatus != NT_STATUS_SUCCESS)
			return B_ERROR;

		const uint8* response = fReceiveBuffer + SMB2_HEADER_SIZE;
		if (get_le16(response) != 9)
			return B_ERROR;
		uint16 outputOffset = get_le16(response + 2);
		uint32 outputLength = get_le32(response + 4);
		// validate with subtraction only: server-controlled values must
		// never be added into a potentially wrapping sum
		if ((size_t)outputOffset > fReceiveLength
			|| (size_t)outputLength > fReceiveLength - outputOffset)
			return B_ERROR;

		// FileBothDirectoryInformation (MS-FSCC 2.4.8). At most one entry
		// comes back per request, but the chain is server-controlled, so
		// every step is still bounds-checked against the buffer end.
		const uint8* entry = fReceiveBuffer + outputOffset;
		const uint8* end = entry + outputLength;
		if ((size_t)(end - entry) < 94) {
			endOfScan = true;
			return B_OK;
		}
		uint32 nameLength = get_le32(entry + 60);
		if ((size_t)(end - entry) - 94 < nameLength)
			return B_ERROR;
			// a truncated first entry means the server is not playing
			// by the single-entry rule at all

		SMBDirEntry& out = entries[entriesRead];
		if (_UTF16ToUTF8(entry + 94, nameLength, out.name, sizeof(out.name))) {
			out.creationTime = get_le64(entry + 8);
			out.lastWriteTime = get_le64(entry + 24);
			out.size = get_le64(entry + 40);
			out.allocationSize = get_le64(entry + 48);
			out.attributes = get_le32(entry + 56);
			out.fileIndex = 0;
			entriesRead++;
		}
		// a name that does not fit is skipped whole rather than
		// truncated: a cut-off name cannot be opened and could collide
		// with another cut-off name
	}
	return B_OK;
}

