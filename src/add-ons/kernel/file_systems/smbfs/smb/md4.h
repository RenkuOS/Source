/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * MD4 message digest, implemented from the algorithm description in
 * RFC 1320. Needed for the NTLM password hash (MS-NLMP).
 */
#ifndef SMB_MD4_H
#define SMB_MD4_H

#include <SupportDefs.h>


struct md4_context {
	uint32	state[4];
	uint64	bitCount;
	uint8	buffer[64];
	size_t	buffered;
};


void	md4_init(md4_context& context);
void	md4_update(md4_context& context, const uint8* data, size_t length);
void	md4_final(md4_context& context, uint8 digest[16]);
void	md4(const uint8* data, size_t length, uint8 digest[16]);


#endif	// SMB_MD4_H
