/*
 * Copyright 2026, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * From air/OS (github.com/airos-works/haiku, branch ble-sc-pairing-112,
 * d2126369c8, src/kits/bluetooth/LEP256.c).
 *
 * P-256 (secp256r1) for LE Secure Connections pairing, from the vendored
 * micro-ecc (src/libs/microecc, BSD 2-clause). Only this curve is built and
 * none of micro-ecc's symbols are
 * exported.
 *
 * Keys here are micro-ecc's: big-endian, the public key X || Y. The caller
 * (LESecureConnectionsCrypto.cpp) converts to and from SMP's wire order.
 */

#define uECC_SUPPORTS_secp160r1 0
#define uECC_SUPPORTS_secp192r1 0
#define uECC_SUPPORTS_secp224r1 0
#define uECC_SUPPORTS_secp256r1 1
#define uECC_SUPPORTS_secp256k1 0
#define uECC_SUPPORT_COMPRESSED_POINT 0

#if defined(__arm__) && !defined(uECC_PLATFORM)
// 32-bit ARM: in C as well, its assembly files are not vendored
#define uECC_PLATFORM uECC_arch_other
#endif

// What micro-ecc includes itself (platform-specific.inc, where the compiler
// defines __unix__, as clang does) has to come before the pragma below: it
// would make open() and the others hidden, and then undefined, symbols.
#include <fcntl.h>
#include <unistd.h>
#ifndef __HAIKU__
#include <sys/random.h>
#endif

#include "LEP256.h"

#pragma GCC visibility push(hidden)

// micro-ecc as it comes; its test helper has no prototype (gcc 2.95
// knows no diagnostic pragmas, so it is declared here)
#include "uECC.h"
int uECC_sign_with_k(const uint8_t* private_key, const uint8_t* message_hash,
	unsigned hash_size, const uint8_t* k, uint8_t* signature,
	uECC_Curve curve);
#include "uECC.c"


static int
le_p256_random(uint8_t* destination, unsigned size)
{
	while (size > 0) {
		unsigned chunk = size > 256 ? 256 : size;
		if (getentropy(destination, chunk) != 0)
			return 0;
		destination += chunk;
		size -= chunk;
	}
	return 1;
}


static void
le_p256_use_entropy(void)
{
	if (uECC_get_rng() != &le_p256_random)
		uECC_set_rng(&le_p256_random);
}


int
le_p256_make_key(uint8_t publicKey[64], uint8_t privateKey[32])
{
	le_p256_use_entropy();
	return uECC_make_key(publicKey, privateKey, uECC_secp256r1());
}


int
le_p256_compute_public_key(const uint8_t privateKey[32],
	uint8_t publicKey[64])
{
	le_p256_use_entropy();
	return uECC_compute_public_key(privateKey, publicKey, uECC_secp256r1());
}


int
le_p256_valid_public_key(const uint8_t publicKey[64])
{
	return uECC_valid_public_key(publicKey, uECC_secp256r1());
}


int
le_p256_shared_secret(const uint8_t publicKey[64],
	const uint8_t privateKey[32], uint8_t secret[32])
{
	le_p256_use_entropy();
	// An off-curve point would leak bits of the private key (the "invalid
	// curve" attack on Bluetooth pairing, CVE-2018-5383).
	if (!uECC_valid_public_key(publicKey, uECC_secp256r1()))
		return 0;
	return uECC_shared_secret(publicKey, privateKey, secret,
		uECC_secp256r1());
}

#pragma GCC visibility pop
