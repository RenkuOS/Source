/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * MD5 message digest, implemented from the algorithm description in
 * RFC 1321.
 */

#include "md5.h"
#include "zeroize.h"

#include <string.h>


static inline uint32
rol32(uint32 value, int bits)
{
	return (value << bits) | (value >> (32 - bits));
}


static void
md5_block(md5_context& context, const uint8* block)
{
	uint32 x[16];
	for (int i = 0; i < 16; i++)
		x[i] = block[i * 4] | (block[i * 4 + 1] << 8) | (block[i * 4 + 2] << 16)
			| ((uint32)block[i * 4 + 3] << 24);

	uint32 a = context.state[0];
	uint32 b = context.state[1];
	uint32 c = context.state[2];
	uint32 d = context.state[3];

	// per-round constants: K[i] = floor(2^32 * abs(sin(i + 1))), RFC 1321
	static const uint32 k[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
		0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
		0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
		0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
		0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
		0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
		0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
		0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
		0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
	};
	static const int s[64] = {
		7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
		5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
		4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
		6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
	};

	for (int i = 0; i < 64; i++) {
		uint32 f;
		int gi;
		if (i < 16) {
			f = (b & c) | (~b & d);
			gi = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c);
			gi = (5 * i + 1) & 15;
		} else if (i < 48) {
			f = b ^ c ^ d;
			gi = (3 * i + 5) & 15;
		} else {
			f = c ^ (b | ~d);
			gi = (7 * i) & 15;
		}
		uint32 temp = d;
		d = c;
		c = b;
		b = b + rol32(a + f + k[i] + x[gi], s[i]);
		a = temp;
	}

	context.state[0] += a;
	context.state[1] += b;
	context.state[2] += c;
	context.state[3] += d;
}


void
md5_init(md5_context& context)
{
	context.state[0] = 0x67452301;
	context.state[1] = 0xefcdab89;
	context.state[2] = 0x98badcfe;
	context.state[3] = 0x10325476;
	context.bitCount = 0;
	context.buffered = 0;
}


void
md5_update(md5_context& context, const uint8* data, size_t length)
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
			md5_block(context, context.buffer);
			context.buffered = 0;
		}
	}
}


void
md5_final(md5_context& context, uint8 digest[16])
{
	uint64 bits = context.bitCount;
	context.buffer[context.buffered++] = 0x80;
	if (context.buffered > 56) {
		while (context.buffered < 64)
			context.buffer[context.buffered++] = 0;
		md5_block(context, context.buffer);
		context.buffered = 0;
	}
	while (context.buffered < 56)
		context.buffer[context.buffered++] = 0;
	for (int i = 0; i < 8; i++)
		context.buffer[context.buffered++] = (bits >> (i * 8)) & 0xff;
	md5_block(context, context.buffer);

	for (int i = 0; i < 4; i++) {
		digest[i * 4] = context.state[i] & 0xff;
		digest[i * 4 + 1] = (context.state[i] >> 8) & 0xff;
		digest[i * 4 + 2] = (context.state[i] >> 16) & 0xff;
		digest[i * 4 + 3] = (context.state[i] >> 24) & 0xff;
	}
}


void
md5(const uint8* data, size_t length, uint8 digest[16])
{
	md5_context context;
	md5_init(context);
	md5_update(context, data, length);
	md5_final(context, digest);
}


void
hmac_md5_init(hmac_md5_context& context, const uint8* key, size_t keyLength)
{
	uint8 keyBlock[64];
	secure_zero(keyBlock, sizeof(keyBlock));
	if (keyLength > 64) {
		md5(key, keyLength, keyBlock);
	} else {
		memcpy(keyBlock, key, keyLength);
	}

	uint8 pad[64];
	for (int i = 0; i < 64; i++)
		pad[i] = keyBlock[i] ^ 0x36;
	md5_init(context.inner);
	md5_update(context.inner, pad, 64);

	for (int i = 0; i < 64; i++)
		pad[i] = keyBlock[i] ^ 0x5c;
	md5_init(context.outer);
	md5_update(context.outer, pad, 64);

	secure_zero(keyBlock, sizeof(keyBlock));
	secure_zero(pad, sizeof(pad));
}


void
hmac_md5_update(hmac_md5_context& context, const uint8* data, size_t length)
{
	md5_update(context.inner, data, length);
}


void
hmac_md5_final(hmac_md5_context& context, uint8 mac[16])
{
	uint8 inner[16];
	md5_final(context.inner, inner);
	md5_update(context.outer, inner, 16);
	md5_final(context.outer, mac);
	secure_zero(inner, sizeof(inner));
	secure_zero(&context, sizeof(context));
		// inner/outer hold the keyed pads; dead after final
}


void
hmac_md5(const uint8* key, size_t keyLength, const uint8* data, size_t length,
	uint8 mac[16])
{
	hmac_md5_context context;
	hmac_md5_init(context, key, keyLength);
	hmac_md5_update(context, data, length);
	hmac_md5_final(context, mac);
}
