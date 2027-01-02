/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_vtd_dmar.h"

static void
test_vtd_caps_and_fault_decode(void)
{
	/* Realistic Intel Skylake+/Alder Lake VT-d CAP & ECAP */
	uint64_t cap = (2ULL << 0)	/* ND = 256 domains */
		| (1ULL << 4)		/* RWBF = 1 */
		| (0x06ULL << 8)	/* SAGAW: 39-bit + 48-bit */
		| (47ULL << 16)		/* MGAW = 48 bits */
		| (0x22ULL << 24)	/* FRO = 0x220 */
		| (1ULL << 40);		/* NFR = 2 regs */
	uint64_t ecap = (0ULL << 0)	/* C = 0 (non-coherent -> clflush needed) */
		| (1ULL << 1)		/* QI = 1 */
		| (1ULL << 6)		/* PT = 1 (pass-through supported) */
		| (1ULL << 7)		/* SC = 1 (snoop control) */
		| (0x10ULL << 8);	/* IRO = 0x100 */

	struct vtd_caps caps;
	vtd_decode_caps(cap, ecap, &caps);
	assert(caps.max_domains == 256 && caps.rwbf && caps.levels == 4);
	assert(caps.aw_code == VTD_CTX_AW_48BIT && caps.mgaw == 48);
	assert(caps.fro_offset == 0x220 && caps.nfr == 2);
	assert(!caps.coherent && caps.passthrough && caps.snoop_control);
	assert(caps.iro_offset == 0x100);

	/* Register window bounds validation */
	size_t reg_size = 0;
	assert(vtd_caps_required_reg_size(&caps, &reg_size) && reg_size == 4096);

	/* Extended FRO beyond 4 KiB requires multi-page mapping */
	struct vtd_caps big_caps = caps;
	big_caps.fro_offset = 0x1000;
	big_caps.nfr = 16;
	assert(vtd_caps_required_reg_size(&big_caps, &reg_size)
		&& reg_size == 8192);

	/* Reject IRO/FRO overlapping core fixed regs (<0x40) or dead all-1s MMIO */
	struct vtd_caps bad_caps = caps;
	bad_caps.iro_offset = 0x020;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	bad_caps = caps;
	bad_caps.fro_offset = 0x030;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	struct vtd_caps qemu_caps = caps;
	qemu_caps.iro_offset = 0x0A0;
	assert(vtd_caps_required_reg_size(&qemu_caps, &reg_size)
		&& reg_size == 4096);
	bad_caps = caps;
	bad_caps.levels = 0;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	vtd_decode_caps(~0ULL, ~0ULL, &bad_caps);
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));

	/* 39-bit-only hardware selects 3-level SLPT */
	uint64_t cap39 = (1ULL << 9);
	vtd_decode_caps(cap39, 1ULL, &caps);
	assert(caps.levels == 3 && caps.aw_code == VTD_CTX_AW_39BIT
		&& caps.coherent);
	assert(vtd_caps_supports_level(&caps, 3)
		&& !vtd_caps_supports_level(&caps, 4)
		&& !vtd_caps_supports_level(&caps, 2));

	uint64_t cap48 = (1ULL << 10);
	vtd_decode_caps(cap48, 1ULL, &caps);
	assert(vtd_caps_supports_level(&caps, 4)
		&& !vtd_caps_supports_level(&caps, 3));
	assert(vtd_level_from_sagaw((uint8_t)((cap39 & cap48) >> 8)) == 0);

	/* FRCD fault record decoding */
	uint64_t frcd_lo = 0x0000000123456000ULL;
	uint64_t frcd_hi = (1ULL << 63) | (1ULL << 62) | (0x06ULL << 32)
		| vtd_make_bdf(1, 0, 0);
	struct vtd_fault_info fi;
	vtd_decode_frcd(frcd_lo, frcd_hi, &fi);
	assert(fi.valid && fi.is_read && fi.reason == 0x06
		&& fi.source_id == 0x0100 && fi.fault_addr == 0x0000000123456000ULL);

	printf("  [PASS] test_vtd_caps_and_fault_decode\n");
}


/* 2. ACPI DMAR Table Parser (Multi-DRHD + RMRR + Corruption Rejection) */

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static void
put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)v);
	put32(p + 4, (uint32_t)(v >> 32));
}

static size_t
dmar_begin(uint8_t *buf, size_t cap, uint8_t haw_raw, uint8_t flags)
{
	memset(buf, 0, cap);
	memcpy(buf, "DMAR", 4);
	buf[36] = haw_raw;
	buf[37] = flags;
	return 48;
}

static void
dmar_finish(uint8_t *buf, size_t len)
{
	buf[9] = 0;
	put32(buf + 4, (uint32_t)len);
	buf[9] = (uint8_t)(0U - vtd_acpi_sum(buf, len));
}

static size_t
dmar_add_drhd(uint8_t *p, uint16_t len, uint8_t flags, uint64_t reg_base)
{
	put16(p, VTD_DMAR_TYPE_DRHD);
	put16(p + 2, len);
	p[4] = flags;
	put64(p + 8, reg_base);
	return len;
}

static size_t
dmar_add_rmrr(uint8_t *p, uint16_t len, uint64_t base, uint64_t limit)
{
	put16(p, VTD_DMAR_TYPE_RMRR);
	put16(p + 2, len);
	put64(p + 8, base);
	put64(p + 16, limit);
	return len;
}

static void
dmar_set_scope(uint8_t *p, uint8_t type, uint8_t bus, uint8_t d0, uint8_t f0,
	int hops, uint8_t d1, uint8_t f1)
{
	p[0] = type;
	p[1] = (uint8_t)(6 + hops * 2);
	p[5] = bus;
	p[6] = d0;
	p[7] = f0;
	if (hops == 2) {
		p[8] = d1;
		p[9] = f1;
	}
}

static void
test_vtd_dmar_parser(void)
{
	uint8_t dmar[256];
	size_t off = dmar_begin(dmar, sizeof(dmar), 38, 1);
	dmar_set_scope(dmar + off + 16, VTD_SCOPE_PCI_ENDPOINT, 0, 2, 0, 1, 0, 0);
	off += dmar_add_drhd(dmar + off, 24, 0, 0xFED90000ULL);
	off += dmar_add_drhd(dmar + off, 16, VTD_DRHD_INCLUDE_ALL, 0xFED91000ULL);
	dmar_set_scope(dmar + off + 24, VTD_SCOPE_PCI_ENDPOINT, 0, 2, 0, 1, 0, 0);
	off += dmar_add_rmrr(dmar + off, 32, 0x7B000000ULL, 0x7EFFFFFFULL);
	dmar_finish(dmar, off);

	struct vtd_dmar_info info;
	assert(vtd_parse_dmar(dmar, off, &info) == 0);
	assert(info.host_addr_width == 39);
	assert(info.drhd_count == 2 && info.rmrr_count == 1);
	assert(info.drhds[0].reg_base == 0xFED90000ULL);
	assert(info.drhds[1].reg_base == 0xFED91000ULL);
	assert(info.rmrrs[0].base_addr == 0x7B000000ULL);
	assert(vtd_find_drhd_for_device(&info, 0, 0, 2, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 0) == 1);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 1) == 1);
	assert(vtd_find_drhd_for_device(&info, 1, 0, 0, 0) == -1);
	assert(vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 2, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 3, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[1], 0, 1, 0, 0));
	assert(vtd_device_has_rmrr(&info, 0, 0, 2, 0));
	assert(!vtd_device_has_rmrr(&info, 0, 1, 0, 0));

	/* Bad checksum, truncated table, and inverted RMRR rejected */
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off, &info) < 0);
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off - 4, &info) < 0);

	uint8_t bad_rmrr[256];
	memcpy(bad_rmrr, dmar, off);
	put64(bad_rmrr + 48 + 24 + 16 + 8, 0x80000000ULL);
	put64(bad_rmrr + 48 + 24 + 16 + 16, 0x70000000ULL);
	dmar_finish(bad_rmrr, off);
	assert(vtd_parse_dmar(bad_rmrr, off, &info) < 0);

	/* Multi-hop scope (path_hops=2) must NOT match root-bus endpoint */
	uint8_t mh[128];
	size_t moff = dmar_begin(mh, sizeof(mh), 38, 0);
	dmar_set_scope(mh + moff + 16, VTD_SCOPE_PCI_ENDPOINT, 0, 1, 0, 2, 0, 0);
	moff += dmar_add_drhd(mh + moff, 26, 0, 0xFED90000ULL);
	dmar_finish(mh, moff);
	assert(vtd_parse_dmar(mh, moff, &info) == 0);
	assert(info.drhds[0].scope_count == 1);
	assert(info.drhds[0].scopes[0].path_hops == 2);
	assert(vtd_find_drhd_for_device(&info, 0, 0, 1, 0) == -1);
	printf("  [PASS] test_vtd_dmar_parser\n");
}

/* 3. Root / Context Entries & DMAR Scope Resolution */

static bool
mock_bridge_lookup(void *ctx, uint16_t seg, uint8_t bus, uint8_t dev,
	uint8_t func, uint8_t *sec_out, uint8_t *sub_out)
{
	int mode = *(const int *)ctx;
	if (seg != 0)
		return false;
	if (bus == 0 && dev == 1 && func == 0) {
		*sec_out = 1;
		*sub_out = 5;
		return true;
	}
	if (bus == 1 && dev == 2 && func == 0) {
		/* mode 0 tests last-hop sec <= cur_bus (1 <= 1); mode 1 is valid */
		*sec_out = (mode == 0) ? 1 : 3;
		*sub_out = (mode == 0) ? 2 : 5;
		return true;
	}
	return false;
}

static void
test_vtd_entries_and_scope_resolution(void)
{
	struct vtd_root_entry re = vtd_encode_root_entry(0x123456789ULL);
	assert(re.lo == (0x123456000ULL | VTD_ROOT_PRESENT) && re.hi == 0);
	struct vtd_context_entry ct = vtd_encode_context_translated(
		0xABCDEF123ULL, 0x1234U, VTD_CTX_AW_48BIT);
	assert(ct.lo == (0xABCDEF000ULL | VTD_CTX_TT_UNTRANS | VTD_CTX_PRESENT));
	assert(ct.hi == ((0x1234ULL << VTD_CTX_DID_SHIFT) | VTD_CTX_AW_48BIT));
	struct vtd_context_entry cp = vtd_encode_context_passthrough(
		VTD_DOMAIN_ID_PASSTHROUGH, VTD_CTX_AW_39BIT);
	assert(cp.lo == (VTD_CTX_TT_PASSTHROUGH | VTD_CTX_PRESENT));
	assert(cp.hi == ((1ULL << VTD_CTX_DID_SHIFT) | VTD_CTX_AW_39BIT));

	/* DRHD 0 (2-hop EP + 2-hop SUBHIER), DRHD 1 (INCLUDE_ALL), RMRR SUBHIER */
	uint8_t buf[256];
	size_t off = dmar_begin(buf, sizeof(buf), 38, 0);
	dmar_set_scope(buf + off + 16, VTD_SCOPE_PCI_ENDPOINT, 0, 1, 0, 2, 0, 0);
	dmar_set_scope(buf + off + 26, VTD_SCOPE_PCI_SUBHIER, 0, 1, 0, 2, 2, 0);
	off += dmar_add_drhd(buf + off, 36, 0, 0xFED90000ULL);
	off += dmar_add_drhd(buf + off, 16, VTD_DRHD_INCLUDE_ALL, 0xFED91000ULL);
	dmar_set_scope(buf + off + 24, VTD_SCOPE_PCI_SUBHIER, 0, 1, 0, 2, 2, 0);
	off += dmar_add_rmrr(buf + off, 34, 0x70000000ULL, 0x7000FFFFULL);
	dmar_finish(buf, off);

	struct vtd_dmar_info info;
	assert(vtd_parse_dmar(buf, off, &info) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 2, 0, 0) == -1);
	assert(vtd_device_has_rmrr(&info, 0, 2, 0, 0));

	/* Bad last-hop sec <= cur_bus stays unresolved and fails closed */
	int mode = 0;
	vtd_resolve_dmar_scopes(&info, mock_bridge_lookup, &mode);
	assert(info.drhds[0].scopes[0].resolved);
	assert(!info.drhds[0].scopes[1].resolved);
	assert(vtd_find_drhd_for_device(&info, 0, 2, 0, 0) == -1);
	assert(vtd_device_has_rmrr(&info, 0, 2, 0, 0));

	/* Valid lookup resolves sub-hierarchy (bridge 01:02.0 + buses [3..5]) */
	mode = 1;
	vtd_resolve_dmar_scopes(&info, mock_bridge_lookup, &mode);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 2, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 4, 0, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 2, 0, 0) == 1);
	assert(vtd_device_has_rmrr(&info, 0, 1, 2, 0));
	assert(vtd_device_has_rmrr(&info, 0, 4, 0, 0));
	assert(!vtd_device_has_rmrr(&info, 0, 2, 0, 0));
	printf("  [PASS] test_vtd_entries_and_scope_resolution\n");
}


int
main(void)
{
	puts("Running Intel VT-d DMAR/capability logic unit tests...");
	test_vtd_caps_and_fault_decode();
	test_vtd_dmar_parser();
	test_vtd_entries_and_scope_resolution();
	puts("ALL VT-D DMAR UNIT TESTS PASSED!");
	return 0;
}
