/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Minimal SPNEGO (RFC 4178) wrapping for NTLMSSP tokens, as carried in
 * SMB session setup security blobs. Only the fixed forms used by NTLM
 * clients are produced; parsing of server tokens walks the DER structure
 * for the embedded NTLMSSP octet string.
 */
#ifndef SMB_SPNEGO_H
#define SMB_SPNEGO_H

#include <SupportDefs.h>


/*!	Wraps an NTLMSSP NEGOTIATE (type 1) token in an SPNEGO NegTokenInit. */
status_t	spnego_wrap_init(const uint8* token, size_t tokenLength,
				uint8* out, size_t size, size_t& outLength);

/*!	Wraps an NTLMSSP AUTHENTICATE (type 3) token in an SPNEGO NegTokenResp. */
status_t	spnego_wrap_response(const uint8* token, size_t tokenLength,
				uint8* out, size_t size, size_t& outLength);

/*!	Extracts the NTLMSSP token (the octet string starting with
	"NTLMSSP\0") from a server NegTokenResp blob.
*/
status_t	spnego_extract_ntlm(const uint8* blob, size_t length,
				const uint8*& token, size_t& tokenLength);


#endif	// SMB_SPNEGO_H
