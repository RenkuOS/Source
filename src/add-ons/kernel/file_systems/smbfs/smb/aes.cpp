/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * AES-128 block cipher, implemented from FIPS 197, and CMAC per
 * NIST SP 800-38B.
 *
 * Note: the S-box is a data-dependent table lookup, so the key can in
 * principle leak through cache timing to a co-resident attacker. For
 * the SMB signing use the key already belongs to the kernel itself and
 * the mount owner, which limits the exposure, but a constant-time
 * (bitsliced) implementation or AES-NI would be strictly better and is
 * a documented follow-up.
 */

#include "aes.h"
#include "zeroize.h"

#include <string.h>


static const uint8 sSBox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5,
	0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
	0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
	0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a,
	0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
	0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
	0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
	0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
	0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17,
	0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
	0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
	0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9,
	0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
	0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
	0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94,
	0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68,
	0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};


static inline uint8
xtime(uint8 value)
{
	return (value << 1) ^ ((value & 0x80) ? 0x1b : 0x00);
}


void
aes128_init(aes128_context& context, const uint8 key[16])
{
	static const uint8 rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
	};

	uint8* words = (uint8*)context.roundKeys;
	memcpy(words, key, 16);
	for (int i = 4; i < 44; i++) {
		uint8 temp[4];
		memcpy(temp, words + (i - 1) * 4, 4);
		if ((i & 3) == 0) {
			uint8 t = temp[0];
			temp[0] = sSBox[temp[1]] ^ rcon[i / 4 - 1];
			temp[1] = sSBox[temp[2]];
			temp[2] = sSBox[temp[3]];
			temp[3] = sSBox[t];
		}
		for (int j = 0; j < 4; j++)
			words[i * 4 + j] = words[(i - 4) * 4 + j] ^ temp[j];
	}
}


void
aes128_encrypt(aes128_context& context, const uint8 input[16], uint8 output[16])
{
	const uint8* keys = (const uint8*)context.roundKeys;
	uint8 state[16];
	for (int i = 0; i < 16; i++)
		state[i] = input[i] ^ keys[i];

	for (int round = 1; round <= 10; round++) {
		// SubBytes
		for (int i = 0; i < 16; i++)
			state[i] = sSBox[state[i]];

		// ShiftRows: state is column-major, state[row + 4 * col]
		uint8 t;
		t = state[1];
		state[1] = state[5];
		state[5] = state[9];
		state[9] = state[13];
		state[13] = t;
		t = state[2];
		state[2] = state[10];
		state[10] = t;
		t = state[6];
		state[6] = state[14];
		state[14] = t;
		t = state[3];
		state[3] = state[15];
		state[15] = state[11];
		state[11] = state[7];
		state[7] = t;

		// MixColumns, except in the final round
		if (round < 10) {
			for (int col = 0; col < 4; col++) {
				uint8* c = state + col * 4;
				uint8 c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];
				c[0] = xtime(c0) ^ (xtime(c1) ^ c1) ^ c2 ^ c3;
				c[1] = c0 ^ xtime(c1) ^ (xtime(c2) ^ c2) ^ c3;
				c[2] = c0 ^ c1 ^ xtime(c2) ^ (xtime(c3) ^ c3);
				c[3] = (xtime(c0) ^ c0) ^ c1 ^ c2 ^ xtime(c3);
			}
		}

		for (int i = 0; i < 16; i++)
			state[i] ^= keys[round * 16 + i];
	}

	memcpy(output, state, 16);
}


// CMAC subkey generation helper: shift a 128-bit big-endian block left by
// one bit, xoring Rb = 0x87 into the last byte on carry.
static void
cmac_double(uint8 block[16])
{
	uint8 carry = 0;
	for (int i = 15; i >= 0; i--) {
		uint8 nextCarry = (block[i] & 0x80) ? 1 : 0;
		block[i] = (block[i] << 1) | carry;
		carry = nextCarry;
	}
	if (carry)
		block[15] ^= 0x87;
}


void
aes_cmac_init(aes_cmac_context& context, const uint8 key[16])
{
	aes128_init(context.aes, key);
	memset(context.state, 0, sizeof(context.state));
	context.buffered = 0;
}


void
aes_cmac_update(aes_cmac_context& context, const uint8* data, size_t length)
{
	while (length > 0) {
		// a completed block is only processed once more data arrives, so
		// that the final block (complete or not) is still in the buffer
		// when aes_cmac_final() runs
		if (context.buffered == 16) {
			for (int i = 0; i < 16; i++)
				context.state[i] ^= context.block[i];
			aes128_encrypt(context.aes, context.state, context.state);
			context.buffered = 0;
		}
		size_t take = 16 - context.buffered;
		if (take > length)
			take = length;
		memcpy(context.block + context.buffered, data, take);
		context.buffered += take;
		data += take;
		length -= take;
	}
}


void
aes_cmac_final(aes_cmac_context& context, uint8 mac[16])
{
	// subkeys: K1 = L << 1, K2 = K1 << 1 with L = AES(K, 0)
	uint8 l[16] = { 0 };
	aes128_encrypt(context.aes, l, l);
	uint8 k1[16];
	memcpy(k1, l, 16);
	cmac_double(k1);

	if (context.buffered == 16) {
		for (int i = 0; i < 16; i++)
			context.state[i] ^= context.block[i] ^ k1[i];
	} else {
		uint8 k2[16];
		memcpy(k2, k1, 16);
		cmac_double(k2);
		context.block[context.buffered] = 0x80;
		for (size_t i = context.buffered + 1; i < 16; i++)
			context.block[i] = 0;
		for (int i = 0; i < 16; i++)
			context.state[i] ^= context.block[i] ^ k2[i];
		secure_zero(k2, sizeof(k2));
	}
	aes128_encrypt(context.aes, context.state, mac);

	secure_zero(l, sizeof(l));
	secure_zero(k1, sizeof(k1));
	secure_zero(&context, sizeof(context));
		// the context holds the expanded key; after final it is dead
}


void
aes_cmac(const uint8 key[16], const uint8* data, size_t length, uint8 mac[16])
{
	aes_cmac_context context;
	aes_cmac_init(context, key);
	aes_cmac_update(context, data, length);
	aes_cmac_final(context, mac);
}
