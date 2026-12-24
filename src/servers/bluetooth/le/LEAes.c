/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */

/*!	\file LEAes.c
	\brief AES-128 for LE pairing: OpenBSD's constant-time AES (Thomas
		Pornin, MIT licence, see aes.c), the one the Wi-Fi drivers use,
		built for bluetooth_server.

	aes.c includes two kernel headers userland does not have; compat/sys/
	has stand-ins for them (Jamfile).
*/

#include <stddef.h>
#include <stdint.h>

// aes.c as it comes; its internal functions have no prototypes (gcc 2.95
// knows no diagnostic pragmas, so they are declared here)
unsigned aes_ct_keysched(uint32_t* comp_skey, const void* key,
	size_t key_len);
void aes_ct_skey_expand(uint32_t* skey, unsigned num_rounds,
	const uint32_t* comp_skey);
void aes_ct_bitslice_encrypt(unsigned num_rounds, const uint32_t* skey,
	uint32_t* q);
void aes_ct_bitslice_invSbox(uint32_t* q);
void aes_ct_bitslice_decrypt(unsigned num_rounds, const uint32_t* skey,
	uint32_t* q);

#include "../../../libs/compat/openbsd_wlan/crypto/aes.c"
