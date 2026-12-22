/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * MD4 message digest, implemented from the algorithm description in
 * RFC 1320.
 */

#include "md4.h"
#include "zeroize.h"

#include <string.h>


static inline uint32
rol32(uint32 value, int bits)
{
	return (value << bits) | (value >> (32 - bits));
}


static void
md4_block(md4_context& context, const uint8* block)
{
	uint32 x[16];
	for (int i = 0; i < 16; i++)
		x[i] = block[i * 4] | (block[i * 4 + 1] << 8) | (block[i * 4 + 2] << 16)
			| ((uint32)block[i * 4 + 3] << 24);

	uint32 a = context.state[0];
	uint32 b = context.state[1];
	uint32 c = context.state[2];
	uint32 d = context.state[3];

	// round 1: f(x,y,z) = (x & y) | (~x & z)
	for (int i = 0; i < 16; i += 4) {
		a = rol32(a + ((b & c) | (~b & d)) + x[i], 3);
		d = rol32(d + ((a & b) | (~a & c)) + x[i + 1], 7);
		c = rol32(c + ((d & a) | (~d & b)) + x[i + 2], 11);
		b = rol32(b + ((c & d) | (~c & a)) + x[i + 3], 19);
	}

	// round 2: g(x,y,z) = (x & y) | (x & z) | (y & z), k = 0x5a827999
	static const int k2[16]
		= { 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 };
	for (int i = 0; i < 16; i += 4) {
		a = rol32(a + ((b & c) | (b & d) | (c & d)) + x[k2[i]] + 0x5a827999, 3);
		d = rol32(d + ((a & b) | (a & c) | (b & c)) + x[k2[i + 1]] + 0x5a827999, 5);
		c = rol32(c + ((d & a) | (d & b) | (a & b)) + x[k2[i + 2]] + 0x5a827999, 9);
		b = rol32(b + ((c & d) | (c & a) | (d & a)) + x[k2[i + 3]] + 0x5a827999, 13);
	}

	// round 3: h(x,y,z) = x ^ y ^ z, k = 0x6ed9eba1
	static const int k3[16]
		= { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };
	for (int i = 0; i < 16; i += 4) {
		a = rol32(a + (b ^ c ^ d) + x[k3[i]] + 0x6ed9eba1, 3);
		d = rol32(d + (a ^ b ^ c) + x[k3[i + 1]] + 0x6ed9eba1, 9);
		c = rol32(c + (d ^ a ^ b) + x[k3[i + 2]] + 0x6ed9eba1, 11);
		b = rol32(b + (c ^ d ^ a) + x[k3[i + 3]] + 0x6ed9eba1, 15);
	}

	context.state[0] += a;
	context.state[1] += b;
	context.state[2] += c;
	context.state[3] += d;
}


void
md4_init(md4_context& context)
{
	context.state[0] = 0x67452301;
	context.state[1] = 0xefcdab89;
	context.state[2] = 0x98badcfe;
	context.state[3] = 0x10325476;
	context.bitCount = 0;
	context.buffered = 0;
}


void
md4_update(md4_context& context, const uint8* data, size_t length)
{
	while (length > 0) {
		size_t space = 64 - context.buffered;
		size_t take = length < space ? length : space;
		memcpy(context.buffer + context.buffered, data, take);
		context.buffered += take;
		data += take;
		length -= take;
		context.bitCount += take * 8;
		if (context.buffered == 64) {
			md4_block(context, context.buffer);
			context.buffered = 0;
		}
	}
}


void
md4_final(md4_context& context, uint8 digest[16])
{
	uint64 bits = context.bitCount;
	context.buffer[context.buffered++] = 0x80;
	if (context.buffered > 56) {
		while (context.buffered < 64)
			context.buffer[context.buffered++] = 0;
		md4_block(context, context.buffer);
		context.buffered = 0;
	}
	while (context.buffered < 56)
		context.buffer[context.buffered++] = 0;
	for (int i = 0; i < 8; i++)
		context.buffer[context.buffered++] = (bits >> (i * 8)) & 0xff;
	md4_block(context, context.buffer);

	for (int i = 0; i < 4; i++) {
		digest[i * 4] = context.state[i] & 0xff;
		digest[i * 4 + 1] = (context.state[i] >> 8) & 0xff;
		digest[i * 4 + 2] = (context.state[i] >> 16) & 0xff;
		digest[i * 4 + 3] = (context.state[i] >> 24) & 0xff;
	}

	secure_zero(&context, sizeof(context));
		// the state chain is keyed by the password hash input
}


void
md4(const uint8* data, size_t length, uint8 digest[16])
{
	md4_context context;
	md4_init(context);
	md4_update(context, data, length);
	md4_final(context, digest);
}
