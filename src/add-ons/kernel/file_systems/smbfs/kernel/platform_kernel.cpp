/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Kernel implementation of the smb platform glue.
 */

#include "../smb/platform.h"

#include <OS.h>
#include <util/Random.h>

#include <string.h>


uint64
smb_nt_time()
{
	// 11644473600 seconds between 1601-01-01 and 1970-01-01
	return ((uint64)real_time_clock() + 11644473600ULL) * 10000000ULL;
}

/*!	Cryptographically secure random bytes, for the NTLMv2 client nonce. */
void
smb_random_bytes(void* buffer, size_t size)
{
	uint8* out = (uint8*)buffer;
	while (size > 0) {
		uint64 value = secure_get_random<uint64>();
		size_t chunk = size < 8 ? size : 8;
		memcpy(out, &value, chunk);
		out += chunk;
		size -= chunk;
	}
}
