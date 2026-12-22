/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * SHA-256 message digest, implemented from FIPS 180-4.
 */

#include "sha256.h"
#include "zeroize.h"

#include <string.h>


static inline uint32
ror32(uint32 value, int bits)
{
	return (value >> bits) | (value << (32 - bits));
}


static void
sha256_block(sha256_context& context, const uint8* block)
{
	static const uint32 k[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
		0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
		0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
		0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
		0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
		0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
		0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
		0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
		0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
	};

	uint32 w[64];
	for (int i = 0; i < 16; i++)
		w[i] = ((uint32)block[i * 4] << 24) | ((uint32)block[i * 4 + 1] << 16)
			| ((uint32)block[i * 4 + 2] << 8) | block[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32 s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32 s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	uint32 a = context.state[0];
	uint32 b = context.state[1];
	uint32 c = context.state[2];
	uint32 d = context.state[3];
	uint32 e = context.state[4];
	uint32 f = context.state[5];
	uint32 g = context.state[6];
	uint32 h = context.state[7];

	for (int i = 0; i < 64; i++) {
		uint32 s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
		uint32 ch = (e & f) ^ (~e & g);
		uint32 temp1 = h + s1 + ch + k[i] + w[i];
		uint32 s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
		uint32 maj = (a & b) ^ (a & c) ^ (b & c);
		uint32 temp2 = s0 + maj;
		h = g;
		g = f;
		f = e;
		e = d + temp1;
		d = c;
		c = b;
		b = a;
		a = temp1 + temp2;
	}

	context.state[0] += a;
	context.state[1] += b;
	context.state[2] += c;
	context.state[3] += d;
	context.state[4] += e;
	context.state[5] += f;
	context.state[6] += g;
	context.state[7] += h;
}


void
sha256_init(sha256_context& context)
{
	context.state[0] = 0x6a09e667;
	context.state[1] = 0xbb67ae85;
	context.state[2] = 0x3c6ef372;
	context.state[3] = 0xa54ff53a;
	context.state[4] = 0x510e527f;
	context.state[5] = 0x9b05688c;
	context.state[6] = 0x1f83d9ab;
	context.state[7] = 0x5be0cd19;
	context.bitCount = 0;
	context.buffered = 0;
}


void
sha256_update(sha256_context& context, const uint8* data, size_t length)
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
			sha256_block(context, context.buffer);
			context.buffered = 0;
		}
	}
}


void
sha256_final(sha256_context& context, uint8 digest[32])
{
	uint64 bits = context.bitCount;
	context.buffer[context.buffered++] = 0x80;
	if (context.buffered > 56) {
		while (context.buffered < 64)
			context.buffer[context.buffered++] = 0;
		sha256_block(context, context.buffer);
		context.buffered = 0;
	}
	while (context.buffered < 56)
		context.buffer[context.buffered++] = 0;
	for (int i = 0; i < 8; i++)
		context.buffer[context.buffered++] = (bits >> ((7 - i) * 8)) & 0xff;
	sha256_block(context, context.buffer);

	for (int i = 0; i < 8; i++) {
		digest[i * 4] = (context.state[i] >> 24) & 0xff;
		digest[i * 4 + 1] = (context.state[i] >> 16) & 0xff;
		digest[i * 4 + 2] = (context.state[i] >> 8) & 0xff;
		digest[i * 4 + 3] = context.state[i] & 0xff;
	}
}


void
sha256(const uint8* data, size_t length, uint8 digest[32])
{
	sha256_context context;
	sha256_init(context);
	sha256_update(context, data, length);
	sha256_final(context, digest);
}


void
hmac_sha256(const uint8* key, size_t keyLength, const uint8* data,
	size_t length, uint8 mac[32])
{
	uint8 keyBlock[64];
	secure_zero(keyBlock, sizeof(keyBlock));
	if (keyLength > 64) {
		sha256(key, keyLength, keyBlock);
	} else {
		memcpy(keyBlock, key, keyLength);
	}

	uint8 pad[64];
	sha256_context context;
	for (int i = 0; i < 64; i++)
		pad[i] = keyBlock[i] ^ 0x36;
	sha256_init(context);
	sha256_update(context, pad, 64);
	sha256_update(context, data, length);
	uint8 inner[32];
	sha256_final(context, inner);

	for (int i = 0; i < 64; i++)
		pad[i] = keyBlock[i] ^ 0x5c;
	sha256_init(context);
	sha256_update(context, pad, 64);
	sha256_update(context, inner, 32);
	sha256_final(context, mac);

	secure_zero(keyBlock, sizeof(keyBlock));
	secure_zero(pad, sizeof(pad));
	secure_zero(inner, sizeof(inner));
	secure_zero(&context, sizeof(context));
		// inner/outer hold the keyed pads; dead after final
}
