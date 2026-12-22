/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Compiler-proof zeroing of key material. A plain memset() on a local
 * array just before it goes out of scope is a dead store the optimiser
 * may legally drop; the volatile pointer forces every byte to be
 * written. The kernel has no explicit_bzero().
 */
#ifndef SMB_ZEROIZE_H
#define SMB_ZEROIZE_H

#include <SupportDefs.h>


static inline void
secure_zero(void* buffer, size_t length)
{
	volatile uint8* p = reinterpret_cast<volatile uint8*>(buffer);
	for (size_t i = 0; i < length; i++)
		p[i] = 0;
}


#endif	// SMB_ZEROIZE_H
