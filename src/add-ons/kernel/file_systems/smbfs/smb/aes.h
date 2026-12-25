/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * AES-128 block cipher (encryption direction only), implemented from
 * FIPS 197, and CMAC per NIST SP 800-38B. Needed for SMB3 signing
 * (AES-128-CMAC).
 */
#ifndef SMB_AES_H
#define SMB_AES_H

#include <SupportDefs.h>


struct aes128_context {
	uint32	roundKeys[44];
};

void	aes128_init(aes128_context& context, const uint8 key[16]);
void	aes128_encrypt(aes128_context& context, const uint8 input[16],
			uint8 output[16]);

void	aes_cmac(const uint8 key[16], const uint8* data, size_t length,
			uint8 mac[16]);
// streaming variant for signing multi-part messages
struct aes_cmac_context {
	aes128_context	aes;
	uint8			block[16];
	size_t			buffered;
	uint8			state[16];
};
void	aes_cmac_init(aes_cmac_context& context, const uint8 key[16]);
void	aes_cmac_update(aes_cmac_context& context, const uint8* data,
			size_t length);
void	aes_cmac_final(aes_cmac_context& context, uint8 mac[16]);


#endif	// SMB_AES_H
