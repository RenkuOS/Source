/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "Connection.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>


// hard cap on one incoming transport frame. The io sizes offered in
// NEGOTIATE are 64 KiB, so legitimate requests are small; compounding
// can inflate them, but anything past 1 MiB is abuse, not a client
// with real work. Together with the connection limit in smbserver.cpp
// this bounds what an unauthenticated client can make the server
// allocate: four framing bytes can no longer cost megabytes per
// connection at will.
static const size_t kMaxFrameSize = 1024 * 1024;

// receive timeout: drops connections whose clients go silent, so a
// dead or hostile peer cannot pin a thread and a descriptor forever.
// Five minutes is generous -- healthy clients talk far more often.
static const int kReceiveTimeoutSeconds = 300;
static const int kSendTimeoutSeconds = 60;

// stable arbitrary server guid for this implementation
static const uint8 kServerGuid[16] = {
	'R', 'E', 'N', 'K', 'U', 'O', 'S', 'S', 'M', 'B', 0, 0, 0, 0, 0, 1
};

// NTLMSSP signature bytes
static const char kNtlmsspSignature[] = "NTLMSSP";


Connection::Connection(int fd)
	:
	fFd(fd),
	fNegotiated(false),
	fSessionEstablished(false),
	fDialect(0),
	fNextSessionSerial(0x1000)
{
	struct timeval timeout;
	timeout.tv_sec = kReceiveTimeoutSeconds;
	timeout.tv_usec = 0;
	setsockopt(fFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	// a client that stops reading must not hold its thread and slot
	// forever either
	timeout.tv_sec = kSendTimeoutSeconds;
	setsockopt(fFd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}


Connection::~Connection()
{
	if (fFd >= 0)
		close(fFd);
}


int32
Connection::_ThreadEntry(void* arg)
{
	// the connection slot was already reserved by the accept loop
	// before this thread was spawned
	Connection* self = (Connection*)arg;
	self->Run();
	delete self;
	atomic_add(&gActiveConnections, -1);
	return 0;
}


bool
Connection::_ReadExact(void* buffer, size_t bytes)
{
	uint8* out = (uint8*)buffer;
	size_t done = 0;
	while (done < bytes) {
		ssize_t got = recv(fFd, out + done, bytes - done, 0);
		if (got <= 0)
			return false;
		done += got;
	}
	return true;
}


bool
Connection::_WriteExact(const void* buffer, size_t bytes)
{
	const uint8* in = (const uint8*)buffer;
	size_t done = 0;
	while (done < bytes) {
		ssize_t sent = send(fFd, in + done, bytes - done, MSG_NOSIGNAL);
		if (sent <= 0)
			return false;
		done += sent;
	}
	return true;
}


// DER helper: append a one-byte-length tag wrap. All SPNEGO blobs built
// here stay well under 128 bytes of content, so short-form lengths are
// correct.
static void
der_put_wrap(WireWriter& out, uint8 tag, const uint8* content, size_t size)
{
	out.Put(&tag, 1);
	uint8 len = (uint8)size;
	out.Put(&len, 1);
	out.Put(content, size);
}


void
Connection::_AppendSpnegoInitialBlob(WireWriter& response)
{
	// GSS-API InitialContextToken: SPNEGO NegTokenInit advertising only
	// the NTLMSSP mechanism (1.3.6.1.4.1.311.2.2.10)
	static const uint8 spnegoOid[] = { 0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02 };
	static const uint8 ntlmOid[] = { 0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01,
		0x82, 0x37, 0x02, 0x02, 0x0a };

	WireWriter mechList;
	mechList.Put(ntlmOid, sizeof(ntlmOid));
	WireWriter mechTypes;
	der_put_wrap(mechTypes, 0x30, mechList.Data(), mechList.Size());
	WireWriter mechTypesCtx;
	der_put_wrap(mechTypesCtx, 0xa0, mechTypes.Data(), mechTypes.Size());
	WireWriter negTokenInit;
	der_put_wrap(negTokenInit, 0x30, mechTypesCtx.Data(), mechTypesCtx.Size());
	WireWriter negTokenInitCtx;
	der_put_wrap(negTokenInitCtx, 0xa0, negTokenInit.Data(), negTokenInit.Size());

	WireWriter content;
	content.Put(spnegoOid, sizeof(spnegoOid));
	content.Put(negTokenInitCtx.Data(), negTokenInitCtx.Size());
	der_put_wrap(response, 0x60, content.Data(), content.Size());
}


void
Connection::_AppendSpnegoResponseToken(WireWriter& response, const uint8* token,
	size_t tokenSize, uint8 state)
{
	// SPNEGO NegTokenResp: negState + optional responseToken
	WireWriter inner;
	uint8 stateBytes[3] = { 0x0a, 0x01, state };
	der_put_wrap(inner, 0xa0, stateBytes, sizeof(stateBytes));
	if (tokenSize > 0) {
		WireWriter octetString;
		der_put_wrap(octetString, 0x04, token, tokenSize);
		WireWriter tokenCtx;
		der_put_wrap(tokenCtx, 0xa2, octetString.Data(), octetString.Size());
		inner.Put(tokenCtx.Data(), tokenCtx.Size());
	}
	WireWriter sequence;
	der_put_wrap(sequence, 0x30, inner.Data(), inner.Size());
	der_put_wrap(response, 0xa1, sequence.Data(), sequence.Size());
}


void
Connection::_AppendNtlmChallenge(WireWriter& response, uint32 clientFlags)
{
	// NTLMSSP CHALLENGE (type 2) with a random server challenge and the
	// server name in the target info. Verification of the client's
	// answer is the auth PR's job; this structure is final.
	uint8 challenge[8];
	{
		int randomFd = open("/dev/urandom", O_RDONLY);
		if (randomFd >= 0) {
			ssize_t got = read(randomFd, challenge, sizeof(challenge));
			close(randomFd);
			if (got != (ssize_t)sizeof(challenge)) {
				// urandom is never expected to fail; a partial read is
				// padded rather than fatal, the challenge only needs to
				// not repeat predictably
				for (size_t i = 0; i < sizeof(challenge); i++)
					challenge[i] ^= (uint8)(system_time() >> (i * 8));
			}
		} else {
			for (size_t i = 0; i < sizeof(challenge); i++)
				challenge[i] = (uint8)(system_time() >> (i * 8));
		}
	}

	const char* serverName = "RENKUOS";
	uint16 nameLen = (uint16)(strlen(serverName) * 2);

	// layout: fixed part through the target-info fields is 48 bytes,
	// the version field occupies 48-55, so the target-info payload
	// starts at 56. Target name is left empty, which the format permits.
	uint16 avSize = 2 + 2 + nameLen + 4;
	uint32 targetInfoOffset = 56;

	WireWriter token;
	token.Put((const uint8*)kNtlmsspSignature, 8);
		// includes the terminator byte the signature is defined with
	token.Put32(2); // message type
	// target name: empty, offset harmless
	token.Put16(0);
	token.Put16(0);
	token.Put32(targetInfoOffset);
	uint32 flags = 0x00000001 // NEGOTIATE_UNICODE
		| 0x00000200 // NEGOTIATE_NTLM
		| 0x00080000 // NEGOTIATE_EXTENDED_SESSION_SECURITY
		| 0x00020000 // TARGET_TYPE_SERVER
		| 0x00800000 // NEGOTIATE_TARGET_INFO
		| 0x02000000; // NEGOTIATE_VERSION
	// the key-size and key-exchange bits are negotiated: clients that
	// offer them expect them echoed (modern NTLM acceptors hard-require
	// 128-bit), servers that never seal are still free to agree, since
	// the bits only constrain the session-key derivation we do not use
	// for signing yet
	flags |= clientFlags & (0x20000000 // NEGOTIATE_128
		| 0x80000000 // NEGOTIATE_56
		| 0x40000000 // NEGOTIATE_KEY_EXCH
		| 0x00000010 // NEGOTIATE_SIGN
		| 0x00008000); // NEGOTIATE_ALWAYS_SIGN
	// the sign bits are echoed as well: the client must be able to sign
	// the final SESSION_SETUP (MS-SMB2 signs it even when signing is not
	// otherwise enforced). Verifying those signatures is a later PR; the
	// skeleton accepts them unchecked, which the header's zero signature
	// field already reflects on the response side
	token.Put32(flags);
	token.Put(challenge, 8);
	token.PutZero(8); // reserved
	token.Put16(avSize);
	token.Put16(avSize);
	token.Put32(targetInfoOffset);
	// version: major(1) minor(1) build(2) reserved(3) revision(1) --
	// 10.0.0 build 0, revision 15
	token.Put16(10); // major 10, minor 0
	token.Put16(0); // build 0
	uint8 revisionBytes[4] = { 0, 0, 0, 0x0f };
	token.Put(revisionBytes, 4);
	// target info: MsvAvNbComputerName + utf16 name + MsvAvEOL
	token.Put16(0x0001);
	token.Put16(nameLen);
	for (const char* c = serverName; *c != '\0'; c++)
		token.Put16((unsigned char)*c);
	token.Put32(0);

	_AppendSpnegoResponseToken(response, token.Data(), token.Size(), 1);
		// accept-incomplete
}


void
Connection::_WriteResponseHeader(WireWriter& response, uint16 command,
	uint32 status, uint64 messageId, uint32 treeId, uint64 sessionId, uint16 credits)
{
	// written sequentially rather than into the buffer directly: every
	// byte then goes through the writer's own failure tracking, and
	// nothing ever writes next to the allocation
	uint32 protocol = SMB2_PROTOCOL_ID;
	uint8 bytes[4];
	put_le32(bytes, protocol);
	response.Put(bytes, 4);
	response.Put16(SMB2_HEADER_SIZE);
	response.Put16(0); // credit charge
	response.Put32(status);
	response.Put16(command);
	response.Put16(credits);
	response.Put32(SMB2_FLAGS_SERVER_TO_REDIR);
	response.Put32(0); // next command; patched when compounding
	response.Put64(messageId);
	response.Put32(0); // reserved
	response.Put32(treeId);
	response.Put64(sessionId);
	response.PutZero(16); // signature stays zero: signing not in use yet
}


bool
Connection::_HandleNegotiate(const uint8* body, size_t size, WireWriter& response)
{
	if (size < 36)
		return false; // caller's STATUS_NOT_SUPPORTED stands

	uint16 dialectCount = get_le16(body + 2);

	// pick the highest dialect both sides implement; capped at 3.0.2 so
	// that no 3.1.1 negotiate-context handling is needed yet
	static const uint16 supported[] = {
		SMB2_DIALECT_302, SMB2_DIALECT_30, SMB2_DIALECT_21, SMB2_DIALECT_202
	};
	uint16 chosen = 0;
	for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]) && chosen == 0;
			i++) {
		for (uint16 d = 0; d < dialectCount; d++) {
			if ((size_t)(36 + 2 * d + 2) > size)
				break;
			if (get_le16(body + 36 + 2 * d) == supported[i]) {
				chosen = supported[i];
				break;
			}
		}
	}
	if (chosen == 0)
		return false;

	fDialect = chosen;
	fNegotiated = true;

	// fixed part is 64 bytes, then the security blob. The security
	// buffer offset is measured from the start of the SMB2 header, so
	// it is 64 (header) + 64 (fixed) = 128 regardless of position.
	response.Put16(65); // structure size
	response.Put16(SMB2_NEGOTIATE_SIGNING_ENABLED);
	response.Put16(chosen);
	response.Put16(0); // negotiate context count / reserved
	response.Put(kServerGuid, 16);
	response.Put32(0); // capabilities: no dfs/leasing/encryption yet
	response.Put32(65536); // max transact size
	response.Put32(65536); // max read size
	response.Put32(65536); // max write size
	struct timeval now;
	gettimeofday(&now, NULL);
	uint64 filetime = ((uint64)now.tv_sec + 11644473600LL) * 10000000LL
		+ now.tv_usec * 10;
	response.Put64(filetime); // system time
	response.Put64(filetime); // server start time
	response.Put16((uint16)(SMB2_HEADER_SIZE + 64)); // security blob offset
	size_t lengthPos = response.Size();
	response.Put16(0); // blob length, patched after writing the blob
	response.Put32(0); // reserved2

	size_t blobStart = response.Size();
	_AppendSpnegoInitialBlob(response);
	response.SetAt(lengthPos, (uint16)(response.Size() - blobStart));
	return true;
}


void
Connection::_HandleSessionSetup(const uint8* body, size_t size, uint64 sessionId,
	WireWriter& response, SessionSetupResult& result)
{
	result.status = NT_STATUS_INVALID_PARAMETER;
	result.sessionId = sessionId;

	if (size < 16)
		return;
	uint16 securityOffset = get_le16(body + 12);
	uint16 securityLength = get_le16(body + 14);

	// offsets are measured from the start of the SMB2 header; the body
	// pointer sits SMB2_HEADER_SIZE bytes into the message, so the blob
	// is at (securityOffset - SMB2_HEADER_SIZE) within the body
	if (securityOffset < SMB2_HEADER_SIZE
		|| (size_t)(securityOffset - SMB2_HEADER_SIZE) + securityLength > size
		|| securityLength == 0) {
		return;
	}
	const uint8* token = body + (securityOffset - SMB2_HEADER_SIZE);

	// classify the embedded NTLM token type by scanning the SPNEGO blob
	// for the NTLMSSP signature -- sufficient here because the only
	// mechanism offered is NTLMSSP, and documented as such
	int32 tokenType = 0;
	uint32 clientFlags = 0;
	for (size_t i = 0; i + 12 <= securityLength; i++) {
		if (memcmp(token + i, kNtlmsspSignature, 7) == 0) {
			tokenType = get_le32(token + i + 8);
			if (tokenType == 1 && i + 16 <= securityLength)
				clientFlags = get_le32(token + i + 12);
			break;
		}
	}

	if (tokenType != 1 && tokenType != 3) {
		result.status = NT_STATUS_LOGON_FAILURE;
		return;
	}

	if (tokenType == 1) {
		// negotiation leg: allocate a session id and send the challenge
		if (result.sessionId == 0)
			result.sessionId = ((uint64)0x524b4f53 << 32) | fNextSessionSerial++;
			// 'RKOS' high bits are implementation-local uniqueness
		result.status = NT_STATUS_MORE_PROCESSING_REQUIRED;
	} else {
		// authenticate leg: verification of the response hash against a
		// user database is the auth PR. The skeleton establishes the
		// session as a guest session -- nothing can be reached through
		// it yet either way, since TREE_CONNECT is not implemented.
		result.status = NT_STATUS_SUCCESS;
	}

	// fixed part is 8 bytes, then the response blob; security buffer
	// offset is 64 (header) + 8 (fixed) = 72
	response.Put16(9); // structure size
	if (tokenType == 3)
		response.Put16(SMB2_SESSION_FLAG_IS_GUEST);
	else
		response.Put16(0);
	response.Put16((uint16)(SMB2_HEADER_SIZE + 8)); // security blob offset
	size_t lengthPos = response.Size();
	response.Put16(0);

	size_t blobStart = response.Size();
	if (tokenType == 1) {
		_AppendNtlmChallenge(response, clientFlags);
	} else {
		_AppendSpnegoResponseToken(response, NULL, 0, 0);
			// accept-completed
	}
	response.SetAt(lengthPos, (uint16)(response.Size() - blobStart));
}


void
Connection::_HandleMessage(const uint8* message, size_t size, WireWriter& response)
{
	if (size < SMB2_HEADER_SIZE)
		return;

	uint16 command = get_le16(message + 12);
	uint64 messageId = get_le64(message + 24);
	uint32 treeId = get_le32(message + 36);
	uint64 sessionId = get_le64(message + 40);
	uint16 creditCharge = get_le16(message + 6);
	if (creditCharge == 0)
		creditCharge = 1;

	const uint8* body = message + SMB2_HEADER_SIZE;
	size_t bodySize = size - SMB2_HEADER_SIZE;

	uint32 status = NT_STATUS_NOT_SUPPORTED;
	size_t headerStart = response.Size();

	// ordering rules: NEGOTIATE must come first, and every command that
	// operates inside a session requires one to be established. ECHO is
	// exempted like the specification's own servers do: it is the
	// liveness probe clients use before and between everything.
	if (command != SMB2_NEGOTIATE && !fNegotiated)
		status = NT_STATUS_INVALID_PARAMETER;
	else if (command != SMB2_NEGOTIATE && command != SMB2_SESSION_SETUP
		&& command != SMB2_ECHO && !fSessionEstablished) {
		status = NT_STATUS_USER_SESSION_DELETED;
	}

	switch (status == NT_STATUS_NOT_SUPPORTED ? command : (uint16)0xffff) {
		case SMB2_NEGOTIATE: {
			_WriteResponseHeader(response, command, NT_STATUS_NOT_SUPPORTED,
				messageId, treeId, sessionId, creditCharge);
			bool negotiated = _HandleNegotiate(body, bodySize, response);
			if (negotiated)
				response.SetAt32(headerStart + 8, NT_STATUS_SUCCESS);
			break;
		}
		case SMB2_SESSION_SETUP: {
			SessionSetupResult result;
			// write the header after the handler decides the session id:
			// handled by writing a provisional header then patching
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleSessionSetup(body, bodySize, sessionId, response, result);
			if (result.status == NT_STATUS_SUCCESS)
				fSessionEstablished = true;
			response.SetAt32(headerStart + 8, result.status);
			response.SetAt64(headerStart + 40, result.sessionId);
			break;
		}
		case SMB2_ECHO:
			_WriteResponseHeader(response, command, NT_STATUS_SUCCESS,
				messageId, treeId, sessionId, creditCharge);
			response.Put16(4); // structure size
			response.Put16(0); // reserved
			break;
		case SMB2_LOGOFF:
			// the session carries no state worth tearing down yet; accepting
			// the logoff keeps client-side disconnect paths clean
			_WriteResponseHeader(response, command, NT_STATUS_SUCCESS,
				messageId, treeId, sessionId, creditCharge);
			response.Put16(4); // structure size
			response.Put16(0); // reserved
			break;
		default:
			_WriteResponseHeader(response, command, status, messageId, treeId,
				sessionId, creditCharge);
			break;
	}
	// note: when the ordering rules above set an error status, the
	// switch sees the pseudo-command 0xffff and lands here with exactly
	// that error -- one response shape for every protocol violation
}


status_t
Connection::Run()
{
	for (;;) {
		uint8 framing[4];
		if (!_ReadExact(framing, 4))
			break;
		uint32 payloadSize = get_be24(framing);
		if (payloadSize == 0 || payloadSize > kMaxFrameSize)
			break;

		uint8* payload = (uint8*)malloc(payloadSize);
		if (payload == NULL)
			break;
		if (!_ReadExact(payload, payloadSize)) {
			free(payload);
			break;
		}

		// process the compounded message chain inside the frame, and
		// compound the responses the same way (MS-SMB2 3.3.5.2.7)
		WireWriter responseFrame;
		size_t offset = 0;
		bool malformed = false;
		while (offset + SMB2_HEADER_SIZE <= payloadSize) {
			const uint8* message = payload + offset;
			size_t remaining = payloadSize - offset;

			// every message must carry the protocol id, and the chain
			// link must be sane: a multiple of 8, at least one header,
			// and strictly inside what remains of the frame. Anything
			// else is a protocol violation -- unchecked, a huge link
			// could wrap the offset and loop the same messages forever
			if (get_le32(message + 0) != SMB2_PROTOCOL_ID) {
				malformed = true;
				break;
			}
			uint32 nextCommand = get_le32(message + 20);
			if (nextCommand != 0
				&& (nextCommand % 8 != 0 || nextCommand < SMB2_HEADER_SIZE
					|| nextCommand >= remaining)) {
				malformed = true;
				break;
			}
			size_t messageSize = nextCommand != 0 ? nextCommand : remaining;

			size_t responseStart = responseFrame.Size();
			_HandleMessage(message, messageSize, responseFrame);

			if (responseFrame.Failed()) {
				// allocation failure or the response cap: nothing that
				// partial answers could make better -- drop the client
				malformed = true;
				break;
			}

			if (nextCommand != 0) {
				// pad this response to 8 bytes and link it to the next
				size_t length = responseFrame.Size() - responseStart;
				size_t padded = (length + 7) & ~(size_t)7;
				if (padded != length)
					responseFrame.PutZero(padded - length);
				responseFrame.SetAt32(responseStart + 20, (uint32)padded);
				offset += nextCommand;
				// a nonzero link promises another whole message; if
				// what remains cannot even hold a header, the frame is
				// corrupt rather than finished
				if (offset + SMB2_HEADER_SIZE > payloadSize) {
					malformed = true;
					break;
				}
			} else {
				break;
			}
		}
		free(payload);
		if (malformed)
			break;

		if (responseFrame.Size() == 0)
			continue;
		uint8 framingOut[4];
		put_be24(framingOut, (uint32)responseFrame.Size());
		if (!_WriteExact(framingOut, 4)
			|| !_WriteExact(responseFrame.Data(), responseFrame.Size())) {
			break;
		}
	}
	return B_OK;
}
