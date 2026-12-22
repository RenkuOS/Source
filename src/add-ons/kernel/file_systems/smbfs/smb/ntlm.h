/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * NTLMv2 authentication messages, implemented from MS-NLMP. Only what
 * SMB session setup needs: type 1 (negotiate) and type 3 (authenticate)
 * generation, type 2 (challenge) parsing, without signing/sealing of
 * NTLM payloads themselves - SMB does its own signing.
 */
#ifndef SMB_NTLM_H
#define SMB_NTLM_H

#include <SupportDefs.h>


struct SMBBuffer;


/*!	Largest possible AUTHENTICATE message: 72 bytes fixed header,
	24 LM + (16 + 28 + 1024 + 4) NT response with a full target info
	list, and 3 x 256 bytes of domain, user and workstation in UTF-16.
*/
#define NTLM_MAX_AUTHENTICATE_SIZE 1936


struct NTLMChallenge {
	uint8	serverChallenge[8];
	uint32	negotiateFlags;
	uint8	targetInfo[1024];
	size_t	targetInfoLength;
	char	targetName[128];
		// server or domain name, UTF-8, informational
};


/*!	Fills in an NTLMSSP NEGOTIATE (type 1) message. */
status_t	ntlm_build_negotiate(uint8* buffer, size_t size,
				size_t& outLength);

/*!	Parses an NTLMSSP CHALLENGE (type 2) message. */
status_t	ntlm_parse_challenge(const uint8* buffer, size_t length,
				NTLMChallenge& challenge);

/*!	Builds an NTLMSSP AUTHENTICATE (type 3) message with NTLMv2 responses
	for the given credentials. Also derives the exported session key
	(16 bytes) that SMB signing uses. Without NTLMSSP_NEGOTIATE_KEY_EXCH
	the exported key equals the session base key, so no key exchange
	and no RC4 are involved. anonymous authentication is expressed by
	empty user and password.
*/
status_t	ntlm_build_authenticate(const NTLMChallenge& challenge,
				const char* user, const char* domain, const char* password,
				const uint8 clientNonce[8], uint8* buffer, size_t size,
				size_t& outLength, uint8 exportedSessionKey[16]);


#endif	// SMB_NTLM_H
