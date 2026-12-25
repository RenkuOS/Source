/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "spnego.h"

#include <string.h>


// DER length encoding: short form below 128, long form otherwise
static size_t
der_length_size(size_t length)
{
	return length < 128 ? 1 : (length < 256 ? 2 : 3);
}


static size_t
der_write_length(uint8* out, size_t length)
{
	if (length < 128) {
		out[0] = length;
		return 1;
	}
	if (length < 256) {
		out[0] = 0x81;
		out[1] = length;
		return 2;
	}
	out[0] = 0x82;
	out[1] = (length >> 8) & 0xff;
	out[2] = length & 0xff;
	return 3;
}


// writes TLV header, returns total header size; content follows
static size_t
der_write_header(uint8* out, uint8 tag, size_t contentLength)
{
	out[0] = tag;
	return 1 + der_write_length(out + 1, contentLength);
}


// DER length of a TLV with the given content length
static size_t
der_tlv_size(size_t contentLength)
{
	return 1 + der_length_size(contentLength) + contentLength;
}


static const uint8 kOIDSPNEGO[] = { 0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02 };
	// 1.3.6.1.5.5.2
static const uint8 kOIDNTLMSSP[] = { 0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01,
	0x82, 0x37, 0x02, 0x02, 0x0a };
	// 1.3.6.1.4.1.311.2.2.10


status_t
spnego_wrap_init(const uint8* token, size_t tokenLength, uint8* out,
	size_t size, size_t& outLength)
{
	// layout, innermost first:
	// mechToken:      a2 len  04 len token          (context 2 octet string)
	// mechTypes:      a0 len  30 len  oid           (context 0 sequence oid)
	// negTokenInit:   a0 len  <mechTypes><mechToken>
	// outer:          60 len  spnegoOID  <negTokenInit>
	// structure:
	// 60 len oid(spnego) a0 len 30 len a0 len 30 len oid(ntlm) a2 len 04 len token
	size_t mechTypesContent = der_tlv_size(sizeof(kOIDNTLMSSP));
	size_t mechTypes = der_tlv_size(mechTypesContent);
	size_t mechTokenContent = der_tlv_size(tokenLength);
	size_t mechToken = der_tlv_size(mechTokenContent);
	size_t sequenceContent = mechTypes + mechToken;
	size_t sequence = der_tlv_size(sequenceContent);
	size_t negInitContent = sequence;
	size_t negInit = der_tlv_size(negInitContent);
	size_t outerContent = sizeof(kOIDSPNEGO) + negInit;
	size_t total = der_tlv_size(outerContent);

	if (total > size)
		return B_ERROR;

	uint8* p = out;
	p += der_write_header(p, 0x60, outerContent);
	memcpy(p, kOIDSPNEGO, sizeof(kOIDSPNEGO));
	p += sizeof(kOIDSPNEGO);
	p += der_write_header(p, 0xa0, negInitContent);
	p += der_write_header(p, 0x30, sequenceContent);
	// mechTypes
	p += der_write_header(p, 0xa0, mechTypesContent);
	p += der_write_header(p, 0x30, sizeof(kOIDNTLMSSP));
	memcpy(p, kOIDNTLMSSP, sizeof(kOIDNTLMSSP));
	p += sizeof(kOIDNTLMSSP);
	// mechToken
	p += der_write_header(p, 0xa2, mechTokenContent);
	p += der_write_header(p, 0x04, tokenLength);
	memcpy(p, token, tokenLength);
	p += tokenLength;

	outLength = p - out;
	return B_OK;
}


status_t
spnego_wrap_response(const uint8* token, size_t tokenLength, uint8* out,
	size_t size, size_t& outLength)
{
	// a1 len 30 len a2 len 04 len token
	// NegTokenResp { responseToken [2] OCTET STRING token }
	size_t octetString = der_tlv_size(tokenLength);
	size_t tokenField = der_tlv_size(octetString);
	size_t sequence = der_tlv_size(tokenField);
	size_t total = der_tlv_size(sequence);

	if (total > size)
		return B_ERROR;

	uint8* p = out;
	p += der_write_header(p, 0xa1, sequence);
	p += der_write_header(p, 0x30, tokenField);
	p += der_write_header(p, 0xa2, octetString);
	p += der_write_header(p, 0x04, tokenLength);
	memcpy(p, token, tokenLength);
	p += tokenLength;

	outLength = p - out;
	return B_OK;
}


/*!	Minimal DER walker: descends into constructed TLVs and reports the
	first octet string whose content starts with the NTLMSSP signature.
*/
static status_t
find_ntlm_token(const uint8* data, size_t length, const uint8*& token,
	size_t& tokenLength, int depth = 0)
{
	// a crafted blob can nest constructed elements deep enough to overflow
	// the kernel stack; real SPNEGO wrapping is four or five levels
	if (depth > 8)
		return B_ERROR;

	size_t pos = 0;
	while (pos + 2 <= length) {
		uint8 tag = data[pos++];
		size_t len = 0;
		uint8 lenByte = data[pos++];
		if ((lenByte & 0x80) == 0) {
			len = lenByte;
		} else {
			int count = lenByte & 0x7f;
			if (count < 1 || count > 2 || pos + count > length)
				return B_ERROR;
			for (int i = 0; i < count; i++)
				len = (len << 8) | data[pos++];
		}
		if (pos + len > length)
			return B_ERROR;
		if (tag == 0x04 && len >= 8 && memcmp(data + pos, "NTLMSSP", 7) == 0
			&& data[pos + 7] == 0) {
			token = data + pos;
			tokenLength = len;
			return B_OK;
		}
		if ((tag & 0x20) != 0) {
			// constructed: descend
			if (find_ntlm_token(data + pos, len, token, tokenLength,
					depth + 1) == B_OK)
				return B_OK;
		}
		pos += len;
	}
	return B_ERROR;
}


status_t
spnego_extract_ntlm(const uint8* blob, size_t length, const uint8*& token,
	size_t& tokenLength)
{
	// raw NTLMSSP pass-through: some servers answer raw when the client
	// sent raw
	if (length >= 8 && memcmp(blob, "NTLMSSP", 7) == 0 && blob[7] == 0) {
		token = blob;
		tokenLength = length;
		return B_OK;
	}
	return find_ntlm_token(blob, length, token, tokenLength);
}
