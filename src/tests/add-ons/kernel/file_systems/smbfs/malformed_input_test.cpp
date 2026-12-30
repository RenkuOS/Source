/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

// host-side hostile-input validation of the smbfs NTLM/SPNEGO parsers.
// Feeds wrapping offsets, maximum-size and truncated inputs, long names
// and deep nesting to ntlm_parse_challenge(), ntlm_build_authenticate()
// and spnego_extract_ntlm(). Any out-of-bounds access or unbounded
// recursion aborts the test under the sanitizers.
//
// Build and run on the host (linux x86_64, from the repository root):
//
//   SMB=src/add-ons/kernel/file_systems/smbfs/smb
//   g++ -O1 -g -fsanitize=address,undefined \
//     -I src/tests/add-ons/kernel/file_systems/smbfs/host_shim \
//     -o /tmp/malformed_input_test \
//     src/tests/add-ons/kernel/file_systems/smbfs/malformed_input_test.cpp \
//     $SMB/ntlm.cpp $SMB/spnego.cpp $SMB/md4.cpp $SMB/md5.cpp
//   /tmp/malformed_input_test
//
// Expected output: every check PASS, ending in MALFORMED-TEST ALL PASS.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/ntlm.h"
#include "../../../../../../add-ons/kernel/file_systems/smbfs/smb/spnego.h"

// the chain supplies smb_nt_time() in a later part; the host test only
// needs any deterministic clock
uint64 smb_nt_time() { return 132539328000000000ULL; }

static int failures = 0;
static void check(bool ok, const char* name) {
	if (ok) printf("PASS %s\n", name);
	else { printf("FAIL %s\n", name); failures++; }
}
static void put32le(uint8* p, uint32 v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void put16le(uint8* p, uint16 v) { p[0]=v; p[1]=v>>8; }

// build a minimal well-formed type-2 challenge, then mutate per test
static size_t build_challenge(uint8* out, size_t cap) {
	memset(out, 0, cap);
	memcpy(out, "NTLMSSP", 8);
	put32le(out + 8, 2);           // type 2
	put16le(out + 12, 0);          // target name len
	put16le(out + 14, 0);
	put32le(out + 16, 0);          // target name offset
	put32le(out + 20, 0x8201);     // flags
	memset(out + 24, 0x42, 8);     // server challenge
	put16le(out + 40, 0);          // target info len
	put16le(out + 42, 0);
	put32le(out + 44, 48);         // target info offset
	return 48;
}

int main() {
	uint8 msg[2048];
	NTLMChallenge ch;

	// --- parse_challenge: baseline must succeed
	size_t len = build_challenge(msg, sizeof(msg));
	check(ntlm_parse_challenge(msg, len, ch) == B_OK, "parse baseline");

	// --- wrapping offset: off 0xfffffff0 + len 0x20 wraps to 0x10 in 32 bit
	len = build_challenge(msg, sizeof(msg));
	put16le(msg + 40, 0x20);
	put32le(msg + 44, 0xfffffff0);
	check(ntlm_parse_challenge(msg, len, ch) != B_OK, "parse wrap targetinfo offset");

	// --- wrapping target name offset
	len = build_challenge(msg, sizeof(msg));
	put16le(msg + 12, 0x10);
	put32le(msg + 16, 0xfffffff8);
	check(ntlm_parse_challenge(msg, len, ch) != B_OK
		|| ch.targetName[0] == 0, "parse wrap targetname offset");

	// --- target info longer than 1024 must be refused, not truncated
	len = build_challenge(msg, sizeof(msg));
	put16le(msg + 40, 1025);
	// place it inside the buffer so the range check alone would pass
	put32le(msg + 44, 48);
	check(ntlm_parse_challenge(msg, sizeof(msg), ch) != B_OK, "parse oversize targetinfo refused");

	// --- exactly 1024 bytes of target info parses, and the blob build
	// below is the case that overflowed the 1052-byte stack array
	len = build_challenge(msg, sizeof(msg));
	put16le(msg + 40, 1024);
	put32le(msg + 44, 48);
	for (int i = 0; i < 1024; i++) msg[48 + i] = (uint8)(i & 0xff);
	check(ntlm_parse_challenge(msg, 48 + 1024, ch) == B_OK
		&& ch.targetInfoLength == 1024, "parse max targetinfo");

	// --- truncated messages
	for (size_t cut = 0; cut < 48; cut++) {
		len = build_challenge(msg, sizeof(msg));
		if (ntlm_parse_challenge(msg, cut, ch) == B_OK) {
			printf("FAIL parse truncated %zu accepted\n", cut); failures++;
		}
	}
	printf("PASS parse truncated 0..47 all refused\n");

	// --- wrong signature and wrong type
	len = build_challenge(msg, sizeof(msg));
	msg[0] = 'X';
	check(ntlm_parse_challenge(msg, len, ch) != B_OK, "parse bad signature");
	len = build_challenge(msg, sizeof(msg));
	put32le(msg + 8, 1);
	check(ntlm_parse_challenge(msg, len, ch) != B_OK, "parse wrong type");

	// --- build_authenticate with maximum target info: ASan/UBSan catch
	// any write past the blob array here
	len = build_challenge(msg, sizeof(msg));
	put16le(msg + 40, 1024);
	put32le(msg + 44, 48);
	for (int i = 0; i < 1024; i++) msg[48 + i] = (uint8)(i & 0xff);
	status_t st = ntlm_parse_challenge(msg, 48 + 1024, ch);
	uint8 out[2048];
	size_t outLen = 0;
	uint8 key[16];
	uint8 nonce[8] = {1,2,3,4,5,6,7,8};
	st = ntlm_build_authenticate(ch, "user", "DOM", "password", nonce,
		out, sizeof(out), outLen, key);
	check(st == B_OK && outLen <= sizeof(out), "authenticate max targetinfo");

	// --- too small an output buffer must fail before writing anything:
	// the canary past the buffer end must survive. 32 bytes is smaller
	// than the fixed 72 byte header, so this catches header writes that
	// happen before the size check, not just payload writes
	uint8 small[32 + 16];
	memset(small, 0xAA, sizeof(small));
	outLen = 0;
	st = ntlm_build_authenticate(ch, "user", "DOM", "password", nonce,
		small, 32, outLen, key);
	bool canary = true;
	for (int i = 0; i < 16; i++) if (small[32 + i] != 0xAA) canary = false;
	check(st != B_OK && canary, "authenticate small buffer no overwrite");

	// --- very long names must not overflow anything
	char longname[600];
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = 0;
	memset(out, 0, sizeof(out));
	outLen = 0;
	st = ntlm_build_authenticate(ch, longname, longname, longname, nonce,
		out, sizeof(out), outLen, key);
	check(true, "authenticate long names survived"); // reaching here = no smash

	// --- anonymous authentication
	outLen = 0;
	st = ntlm_build_authenticate(ch, "", "", "", nonce, out, sizeof(out),
		outLen, key);
	check(st == B_OK, "authenticate anonymous");

	// --- spnego: deep nesting must be refused, not recursed into a crash
	// every level claims exactly the remaining space minus its own 4 byte
	// header, so the nesting really is as deep as the buffer allows
	// (~120 levels here) instead of ending at the second one
	uint8 deep[512];
	size_t pos = 0;
	while (pos + 4 < sizeof(deep)) {
		size_t content = sizeof(deep) - pos - 4;
		deep[pos++] = 0xa0;      // constructed context tag
		deep[pos++] = 0x82;      // long-form length, 2 bytes
		deep[pos++] = (content >> 8) & 0xff;
		deep[pos++] = content & 0xff;
	}
	const uint8* tok = NULL;
	size_t tokLen = 0;
	st = spnego_extract_ntlm(deep, pos, tok, tokLen);
	check(st != B_OK, "spnego deep nesting refused with an error");

	// --- spnego: truncated / garbage inputs must fail cleanly
	for (size_t cut = 0; cut < 16; cut++)
		spnego_extract_ntlm(deep, cut, tok, tokLen);
	check(true, "spnego truncated inputs survived");

	// --- spnego: valid roundtrip — wrap a type-1 token, extract it back
	uint8 neg[64];
	size_t negLen = 0;
	st = ntlm_build_negotiate(neg, sizeof(neg), negLen);
	uint8 wrapped[256];
	size_t wrappedLen = 0;
	st = spnego_wrap_init(neg, negLen, wrapped, sizeof(wrapped), wrappedLen);
	check(st == B_OK, "spnego wrap init");
	if (st == B_OK) {
		tok = NULL; tokLen = 0;
		st = spnego_extract_ntlm(wrapped, wrappedLen, tok, tokLen);
		check(st == B_OK && tokLen == negLen && memcmp(tok, neg, negLen) == 0,
			"spnego roundtrip");
	}

	printf(failures ? "MALFORMED-TEST FAILURES: %d\n" : "MALFORMED-TEST ALL PASS\n", failures);
	return failures ? 1 : 0;
}
