/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "ntlm.h"
#include "zeroize.h"

#include "md4.h"
#include "md5.h"

#include <string.h>


static const char kSignature[8] = { 'N', 'T', 'L', 'M', 'S', 'S', 'P', 0 };

// negotiate flags (MS-NLMP 2.2.2.5), restricted to what this client does
static const uint32 kNegotiateUnicode = 0x00000001;
static const uint32 kNegotiateOEM = 0x00000002;
static const uint32 kRequestTarget = 0x00000004;
static const uint32 kNegotiateNTLM = 0x00000200;
static const uint32 kNegotiateDomainSupplied = 0x00001000;
static const uint32 kNegotiateWorkstationSupplied = 0x00002000;
static const uint32 kNegotiateAlwaysSign = 0x00008000;
static const uint32 kNegotiateTargetTypeServer = 0x00020000;
static const uint32 kNegotiateExtendedSessionSecurity = 0x00080000;
	// NTLMv2 / NTLM2 session security
static const uint32 kNegotiateTargetInfo = 0x00800000;
static const uint32 kNegotiateVersion = 0x02000000;
static const uint32 kNegotiate128 = 0x20000000;
static const uint32 kNegotiate56 = 0x80000000;

static const uint32 kOurFlags = kNegotiateUnicode | kRequestTarget
	| kNegotiateNTLM | kNegotiateAlwaysSign | kNegotiateExtendedSessionSecurity
	| kNegotiateTargetInfo | kNegotiateVersion | kNegotiate128 | kNegotiate56;


static inline void
put16(uint8* p, uint16 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}


static inline void
put32(uint8* p, uint32 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}


static inline uint16
get16(const uint8* p)
{
	return p[0] | (p[1] << 8);
}


static inline uint32
get32(const uint8* p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32)p[3] << 24);
}


// security buffer: length, allocated length, offset
static inline void
put_secbuf(uint8* p, uint16 length, uint32 offset)
{
	put16(p, length);
	put16(p + 2, length);
	put32(p + 4, offset);
}


/*!	Append s as UTF-16LE. Input is treated as ISO-8859-1-ish bytes, which
	covers ASCII exactly; full UTF-8 conversion is a user-interface concern
	(the mount API takes UTF-8 and this limitation is documented there).
*/
static size_t
to_utf16le(const char* s, uint8* out, size_t outSize)
{
	size_t count = 0;
	while (*s != 0 && count + 2 <= outSize) {
		out[count++] = (uint8)*s++;
		out[count++] = 0;
	}
	return count;
}


/*!	Uppercase ASCII letters only; NTLM case conversion is Unicode-aware in
	theory, but for the ASCII range this is exact.
*/
static size_t
to_utf16le_upper(const char* s, uint8* out, size_t outSize)
{
	size_t count = 0;
	while (*s != 0 && count + 2 <= outSize) {
		char c = *s++;
		if (c >= 'a' && c <= 'z')
			c -= 'a' - 'A';
		out[count++] = (uint8)c;
		out[count++] = 0;
	}
	return count;
}


/*!	Windows file time: 100 ns intervals since 1601-01-01 UTC. */
static uint64
nt_time_now()
{
	// unix time via a passed-in clock would be cleaner; the kernel has
	// real_time_clock_usecs(). Use a small abstraction so the host tests
	// can link.
	extern uint64 smb_nt_time();
	return smb_nt_time();
}


status_t
ntlm_build_negotiate(uint8* buffer, size_t size, size_t& outLength)
{
	// header 32 bytes + version 8 bytes, no payloads: domain/workstation
	// are omitted in the negotiate message
	if (size < 40)
		return B_ERROR;
	memset(buffer, 0, 40);
	memcpy(buffer, kSignature, 8);
	put32(buffer + 8, 1);
	put32(buffer + 12, kOurFlags);
	// version 6.0.0.0, build 0, NTLMSSP revision 15 (MS-NLMP 2.2.2.10)
	buffer[32] = 6;
	put16(buffer + 34, 0);
	put32(buffer + 36, 0);
		// build number
	buffer[39] = 15;
	outLength = 40;
	return B_OK;
}


status_t
ntlm_parse_challenge(const uint8* buffer, size_t length, NTLMChallenge& challenge)
{
	if (length < 48 || memcmp(buffer, kSignature, 8) != 0 || get32(buffer + 8) != 2)
		return B_ERROR;

	memcpy(challenge.serverChallenge, buffer + 24, 8);
	challenge.negotiateFlags = get32(buffer + 20);

	uint16 targetInfoLen = get16(buffer + 40);
	uint32 targetInfoOff = get32(buffer + 44);
	// a truncated AV pair list produces a wrong NTLMv2 response and the
	// login fails with no hint as to why, so refuse it here instead
	if (targetInfoLen > sizeof(challenge.targetInfo))
		return B_BAD_DATA;
	// bounds-check by subtraction: the addition form can wrap and pass
	if ((size_t)targetInfoOff > length || targetInfoLen > length - targetInfoOff)
		return B_ERROR;
	challenge.targetInfoLength = targetInfoLen;
	memcpy(challenge.targetInfo, buffer + targetInfoOff, challenge.targetInfoLength);

	// target name (present when RequestTarget was negotiated)
	uint16 targetNameLen = get16(buffer + 12);
	uint32 targetNameOff = get32(buffer + 16);
	challenge.targetName[0] = 0;
	if (targetNameLen > 0 && (size_t)targetNameOff <= length
		&& targetNameLen <= length - targetNameOff) {
		size_t out = 0;
		for (uint16 i = 0; i + 1 < targetNameLen
				&& out < sizeof(challenge.targetName) - 1; i += 2)
			challenge.targetName[out++] = buffer[targetNameOff + i];
		challenge.targetName[out] = 0;
	}
	return B_OK;
}


/*!	NT hash: MD4 of the UTF-16LE password. */
static void
nt_hash(const char* password, uint8 out[16])
{
	uint8 unicode[512];
	size_t length = to_utf16le(password, unicode, sizeof(unicode));
	md4(unicode, length, out);
	secure_zero(unicode, sizeof(unicode));
}


/*!	response key: HMAC-MD5(ntHash, utf16upper(user) + utf16(domain)) */
static void
v2_response_key(const uint8 ntHash[16], const char* user, const char* domain,
	uint8 out[16])
{
	uint8 concat[512];
	size_t length = to_utf16le_upper(user, concat, sizeof(concat) - 256);
	length += to_utf16le(domain, concat + length, sizeof(concat) - length);
	hmac_md5(ntHash, 16, concat, length, out);
	secure_zero(concat, sizeof(concat));
}


status_t
ntlm_build_authenticate(const NTLMChallenge& challenge, const char* user,
	const char* domain, const char* password, const uint8 clientNonce[8],
	uint8* buffer, size_t size, size_t& outLength, uint8 exportedSessionKey[16])
{
	// fixed header: 64 bytes + 8 bytes version = 72; payloads after.
	// the exact size check happens once all payload lengths are known,
	// before anything is copied
	bool anonymous = user[0] == 0 && password[0] == 0;

	// --- build the NTLMv2 client challenge blob (MS-NLMP 3.3.2 "temp")
	uint8 blob[28 + 1024 + 4];
	// 28 bytes fixed header, up to 1024 of target info, 4 trailing zero bytes
	size_t blobLength = 0;
	memset(blob + blobLength, 0, 8);
	blob[0] = 0x01;
	blob[1] = 0x01;
	blobLength = 8;
	uint64 now = nt_time_now();
	for (int i = 0; i < 8; i++)
		blob[blobLength++] = (now >> (i * 8)) & 0xff;
	memcpy(blob + blobLength, clientNonce, 8);
	blobLength += 8;
	memset(blob + blobLength, 0, 4);
	blobLength += 4;
	memcpy(blob + blobLength, challenge.targetInfo, challenge.targetInfoLength);
	blobLength += challenge.targetInfoLength;
	memset(blob + blobLength, 0, 4);
	blobLength += 4;

	uint8 ntResponse[16 + sizeof(blob)];
	size_t ntResponseLength = 0;
	uint8 sessionBaseKey[16];
	memset(sessionBaseKey, 0, 16);
	memset(ntResponse, 0, sizeof(ntResponse));

	if (!anonymous) {
		uint8 ntHash[16];
		nt_hash(password, ntHash);
		uint8 responseKey[16];
		v2_response_key(ntHash, user, domain, responseKey);

		// NTProofStr = HMAC-MD5(responseKey, serverChallenge || blob)
		hmac_md5_context hmac;
		hmac_md5_init(hmac, responseKey, 16);
		hmac_md5_update(hmac, challenge.serverChallenge, 8);
		hmac_md5_update(hmac, blob, blobLength);
		uint8 proof[16];
		hmac_md5_final(hmac, proof);

		memcpy(ntResponse, proof, 16);
		memcpy(ntResponse + 16, blob, blobLength);
		ntResponseLength = 16 + blobLength;

		// session base key = HMAC-MD5(responseKey, NTProofStr)
		hmac_md5(responseKey, 16, proof, 16, sessionBaseKey);

		secure_zero(ntHash, sizeof(ntHash));
		secure_zero(responseKey, sizeof(responseKey));
		secure_zero(proof, sizeof(proof));
	}

	// LM response: NTLMv2 style - HMAC over server+client nonce appended
	// with the client nonce (MS-NLMP 3.3.2)
	uint8 lmResponse[24];
	if (!anonymous) {
		uint8 ntHash[16];
		nt_hash(password, ntHash);
		uint8 responseKey[16];
		v2_response_key(ntHash, user, domain, responseKey);
		hmac_md5_context hmac;
		hmac_md5_init(hmac, responseKey, 16);
		hmac_md5_update(hmac, challenge.serverChallenge, 8);
		hmac_md5_update(hmac, clientNonce, 8);
		hmac_md5_final(hmac, lmResponse);
		memcpy(lmResponse + 16, clientNonce, 8);
		secure_zero(ntHash, sizeof(ntHash));
		secure_zero(responseKey, sizeof(responseKey));
	} else {
		// anonymous: single zero byte per MS-NLMP 3.3.2 for LM; NT empty
		memset(lmResponse, 0, sizeof(lmResponse));
		lmResponse[0] = 0;
	}
	size_t lmResponseLength = anonymous ? 1 : 24;

	// payload layout after the 72 byte header:
	// lm response, nt response, domain utf16, user utf16, workstation utf16,
	// (no encrypted session key)
	uint8 domain16[256];
	size_t domainLength = to_utf16le(domain, domain16, sizeof(domain16));
	uint8 user16[256];
	size_t userLength = anonymous ? 0
		: to_utf16le(user, user16, sizeof(user16));
	uint8 workstation16[256];
	size_t workstationLength = to_utf16le("RENKUOS", workstation16,
		sizeof(workstation16));

	// the buffer has to hold everything before ANYTHING is written to it,
	// the fixed header included: checking after the fact cannot prevent
	// an overflow, only report one
	size_t needed = 72 + lmResponseLength + ntResponseLength + domainLength
		+ userLength + workstationLength;
	if (size < needed) {
		secure_zero(sessionBaseKey, sizeof(sessionBaseKey));
		return B_BUFFER_OVERFLOW;
	}

	// --- assemble the message
	memset(buffer, 0, 72);
	memcpy(buffer, kSignature, 8);
	put32(buffer + 8, 3);
	uint32 flags = challenge.negotiateFlags & kOurFlags;
		// reflect what the server supports, limited to what we do
	flags |= kNegotiateDomainSupplied;
	put32(buffer + 60, flags);
	// version
	buffer[64] = 6;
	buffer[71] = 15;

	size_t payloadOffset = 72;
	put_secbuf(buffer + 12, lmResponseLength, payloadOffset);
	memcpy(buffer + payloadOffset, lmResponse, lmResponseLength);
	payloadOffset += lmResponseLength;

	put_secbuf(buffer + 20, ntResponseLength, payloadOffset);
	memcpy(buffer + payloadOffset, ntResponse, ntResponseLength);
	payloadOffset += ntResponseLength;

	put_secbuf(buffer + 28, domainLength, payloadOffset);
	memcpy(buffer + payloadOffset, domain16, domainLength);
	payloadOffset += domainLength;

	put_secbuf(buffer + 36, userLength, payloadOffset);
	memcpy(buffer + payloadOffset, user16, userLength);
	payloadOffset += userLength;

	put_secbuf(buffer + 44, workstationLength, payloadOffset);
	memcpy(buffer + payloadOffset, workstation16, workstationLength);
	payloadOffset += workstationLength;

	put_secbuf(buffer + 52, 0, payloadOffset);
		// no encrypted session key: KEY_EXCH is not negotiated

	// without key exchange the exported session key is the session base key
	memcpy(exportedSessionKey, sessionBaseKey, 16);
	secure_zero(sessionBaseKey, sizeof(sessionBaseKey));

	outLength = payloadOffset;
	return B_OK;
}
