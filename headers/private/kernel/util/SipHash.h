/*
 * Copyright 2026, Andrea Bernardi. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef KERNEL_UTIL_SIP_HASH_H
#define KERNEL_UTIL_SIP_HASH_H


#include <SupportDefs.h>


struct sip_hash_key {
	uint64	k0;
	uint64	k1;
};


static inline void
sip_hash_round(uint64& v0, uint64& v1, uint64& v2, uint64& v3)
{
#define SIP_HASH_ROTATE(x, b) (((x) << (b)) | ((x) >> (64 - (b))))
	v0 += v1; v1 = SIP_HASH_ROTATE(v1, 13); v1 ^= v0;
	v0 = SIP_HASH_ROTATE(v0, 32);
	v2 += v3; v3 = SIP_HASH_ROTATE(v3, 16); v3 ^= v2;
	v0 += v3; v3 = SIP_HASH_ROTATE(v3, 21); v3 ^= v0;
	v2 += v1; v1 = SIP_HASH_ROTATE(v1, 17); v1 ^= v2;
	v2 = SIP_HASH_ROTATE(v2, 32);
#undef SIP_HASH_ROTATE
}


/*!	SipHash-2-4 of \a count 64 bit words: a hash whose results cannot be
	predicted without knowing the \a key.
*/
static inline uint64
sip_hash(const sip_hash_key& key, const uint64* words, size_t count)
{
	uint64 v0 = key.k0 ^ 0x736f6d6570736575ULL;
	uint64 v1 = key.k1 ^ 0x646f72616e646f6dULL;
	uint64 v2 = key.k0 ^ 0x6c7967656e657261ULL;
	uint64 v3 = key.k1 ^ 0x7465646279746573ULL;

	for (size_t i = 0; i <= count; i++) {
		// the last word only holds the length in bytes
		const uint64 word = i < count ? words[i] : (uint64)(count * 8) << 56;
		v3 ^= word;
		sip_hash_round(v0, v1, v2, v3);
		sip_hash_round(v0, v1, v2, v3);
		v0 ^= word;
	}

	v2 ^= 0xff;
	for (int i = 0; i < 4; i++)
		sip_hash_round(v0, v1, v2, v3);

	return v0 ^ v1 ^ v2 ^ v3;
}


#endif	// KERNEL_UTIL_SIP_HASH_H
