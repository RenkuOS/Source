/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * SHA-256 message digest, implemented from FIPS 180-4.
 * Needed for HMAC-SHA256 in SMB 2.x signing and the SMB 3.x signing
 * key derivation (KDF in counter mode, SP 800-108).
 */
#ifndef SMB_SHA256_H
#define SMB_SHA256_H

#include <SupportDefs.h>


struct sha256_context {
	uint32	state[8];
	uint64	bitCount;
	uint8	buffer[64];
	size_t	buffered;
};


void	sha256_init(sha256_context& context);
void	sha256_update(sha256_context& context, const uint8* data,
			size_t length);
void	sha256_final(sha256_context& context, uint8 digest[32]);
void	sha256(const uint8* data, size_t length, uint8 digest[32]);

void	hmac_sha256(const uint8* key, size_t keyLength, const uint8* data,
			size_t length, uint8 mac[32]);


#endif	// SMB_SHA256_H
