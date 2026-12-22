/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * MD5 message digest, implemented from the algorithm description in
 * RFC 1321. Needed for HMAC-MD5 in NTLMv2 authentication.
 */
#ifndef SMB_MD5_H
#define SMB_MD5_H

#include <SupportDefs.h>


struct md5_context {
	uint32	state[4];
	uint64	bitCount;
	uint8	buffer[64];
	size_t	buffered;
};


void	md5_init(md5_context& context);
void	md5_update(md5_context& context, const uint8* data, size_t length);
void	md5_final(md5_context& context, uint8 digest[16]);
void	md5(const uint8* data, size_t length, uint8 digest[16]);

void	hmac_md5(const uint8* key, size_t keyLength, const uint8* data,
			size_t length, uint8 mac[16]);
// streaming variant for signing multi-part messages
struct hmac_md5_context {
	md5_context	inner;
	md5_context	outer;
};
void	hmac_md5_init(hmac_md5_context& context, const uint8* key,
			size_t keyLength);
void	hmac_md5_update(hmac_md5_context& context, const uint8* data,
			size_t length);
void	hmac_md5_final(hmac_md5_context& context, uint8 mac[16]);


#endif	// SMB_MD5_H
