/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

// host-side validation of the smbfs crypto primitives against the
// published test vectors: MD4 (RFC 1320), MD5 (RFC 1321), HMAC-MD5 and
// HMAC-SHA256 (RFC 4231), SHA-256 (FIPS 180-4), AES-128 (FIPS 197) and
// AES-CMAC (RFC 4493).
//
// Build and run on the host (linux x86_64, from the repository root):
//
//   SMB=src/add-ons/kernel/file_systems/smbfs/smb
//   g++ -O1 -o /tmp/crypto_vector_test \
//     -I src/tests/add-ons/kernel/file_systems/smbfs/host_shim \
//     src/tests/add-ons/kernel/file_systems/smbfs/crypto_vector_test.cpp \
//     $SMB/md4.cpp $SMB/md5.cpp $SMB/sha256.cpp $SMB/aes.cpp
//   /tmp/crypto_vector_test
//
// Expected output: every line PASS.
#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef uint8_t uint8; typedef uint32_t uint32; typedef uint64_t uint64;
typedef int32_t int32; typedef int64_t int64; typedef uint16_t uint16; typedef int16_t int16;
typedef uint8 uchar; typedef unsigned int uint; typedef int status_t;
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/md4.h"
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/md5.h"
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/sha256.h"
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/aes.h"

static int failures = 0;
static void hexout(const uint8* d, int n, char* out) { for (int i=0;i<n;i++) sprintf(out+i*2,"%02x",d[i]); out[n*2]=0; }
static void check(const char* name, const uint8* got, const char* expectHex, int n) {
	char h[80]; hexout(got,n,h);
	if (strcmp(h,expectHex)==0) printf("PASS %s\n",name);
	else { printf("FAIL %s\n  got    %s\n  expect %s\n",name,h,expectHex); failures++; }
}

int main() {
	uint8 d[32];
	// RFC 1320 MD4 vectors
	md4((const uint8*)"",0,d); check("md4 empty",d,"31d6cfe0d16ae931b73c59d7e0c089c0",16);
	md4((const uint8*)"abc",3,d); check("md4 abc",d,"a448017aaf21d8525fc10ae87aa6729d",16);
	md4((const uint8*)"abcdefghijklmnopqrstuvwxyz",26,d); check("md4 alpha",d,"d79e1c308aa5bbcdeea8ed63df412da9",16);
	// RFC 1321 MD5 vectors
	md5((const uint8*)"",0,d); check("md5 empty",d,"d41d8cd98f00b204e9800998ecf8427e",16);
	md5((const uint8*)"abc",3,d); check("md5 abc",d,"900150983cd24fb0d6963f7d28e17f72",16);
	md5((const uint8*)"abcdefghijklmnopqrstuvwxyz",26,d); check("md5 alpha",d,"c3fcd3d76192e4007dfb496cca67e13b",16);
	// RFC 4231 HMAC-MD5 case 1
	uint8 key1[16]; memset(key1,0x0b,16);
	hmac_md5(key1,16,(const uint8*)"Hi There",8,d); check("hmac-md5 rfc4231-1",d,"9294727a3638bb1c13f48ef8158bfc9d",16);
	// SHA-256 vectors
	sha256((const uint8*)"",0,d); check("sha256 empty",d,"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",32);
	sha256((const uint8*)"abc",3,d); check("sha256 abc",d,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",32);
	// RFC 4231 HMAC-SHA256 case 1
	uint8 key2[20]; memset(key2,0x0b,20);
	hmac_sha256(key2,20,(const uint8*)"Hi There",8,d); check("hmac-sha256 rfc4231-1",d,"b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",32);
	// FIPS 197 AES-128 example: key 000102..0f, pt 00112233445566778899aabbccddeeff -> ct 69c4e0d86a7b0430d8cdb78070b4c55a
	uint8 aeskey[16], pt[16], ct[16];
	for (int i=0;i<16;i++) aeskey[i]=i;
	uint8 ptv[16]={0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
	memcpy(pt,ptv,16);
	aes128_context ac; aes128_init(ac,aeskey); aes128_encrypt(ac,pt,ct);
	check("aes128 fips197",ct,"69c4e0d86a7b0430d8cdb78070b4c55a",16);
	// RFC 4493 AES-CMAC vectors: key 2b7e151628aed2a6abf7158809cf4f3c
	uint8 ck[16]={0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
	aes_cmac(ck,(const uint8*)"",0,d); check("cmac empty",d,"bb1d6929e95937287fa37d129b756746",16);
	uint8 m16[16]={0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a};
	aes_cmac(ck,m16,16,d); check("cmac 16",d,"070a16b46b4d4144f79bdd9dd04a287c",16);
	uint8 m40[40]; memcpy(m40,m16,16);
	uint8 m40rest[24]={0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11};
	memcpy(m40+16,m40rest,24);
	aes_cmac(ck,m40,40,d); check("cmac 40",d,"dfa66747de9ae63030ca32611497c827",16);
	uint8 m64[64]; memcpy(m64,m40,40);
	uint8 m64rest[24]={0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
	memcpy(m64+40,m64rest,24);
	aes_cmac(ck,m64,64,d); check("cmac 64",d,"51f0bebf7e3b9d92fc49741779363cfe",16);
	// streaming cmac == one-shot
	aes_cmac_context cc; aes_cmac_init(cc,ck);
	aes_cmac_update(cc,m64,13); aes_cmac_update(cc,m64+13,40); aes_cmac_update(cc,m64+53,11);
	aes_cmac_final(cc,d); check("cmac streaming",d,"51f0bebf7e3b9d92fc49741779363cfe",16);

	printf(failures? "FAILURES: %d\n" : "ALL CRYPTO VECTORS PASS\n", failures);
	return failures?1:0;
}
