/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_igd_display.h"
#include "nvmm_vtd_logic.h"

/* -------------------------------------------------------------------------- */
/* Mock Page Pool for Pure SLPT Unit Tests                                    */
/* -------------------------------------------------------------------------- */

#define MOCK_MAX_PAGES	512U

struct mock_page_slot {
	bool in_use;
	uint64_t pa;
	void *va;
};

struct mock_pool {
	struct mock_page_slot slots[MOCK_MAX_PAGES];
	uint64_t next_pa;
	uint32_t live_pages;
	uint64_t clflush_calls;
};

static void *
mock_alloc_page(void *ctx, uint64_t *pa_out)
{
	struct mock_pool *p = (struct mock_pool *)ctx;
	uint32_t i;
	for (i = 0; i < MOCK_MAX_PAGES; i++) {
		if (!p->slots[i].in_use) {
			void *va = calloc(1, VTD_PAGE_SIZE);
			assert(va != NULL);
			p->slots[i].in_use = true;
			p->slots[i].va = va;
			p->slots[i].pa = p->next_pa;
			p->next_pa += VTD_PAGE_SIZE;
			p->live_pages++;
			*pa_out = p->slots[i].pa;
			return va;
		}
	}
	return NULL;
}

static void *
mock_pa_to_va(void *ctx, uint64_t pa)
{
	struct mock_pool *p = (struct mock_pool *)ctx;
	uint32_t i;
	for (i = 0; i < MOCK_MAX_PAGES; i++) {
		if (p->slots[i].in_use && p->slots[i].pa == pa)
			return p->slots[i].va;
	}
	return NULL;
}

static void
mock_free_page(void *ctx, void *va, uint64_t pa)
{
	struct mock_pool *p = (struct mock_pool *)ctx;
	uint32_t i;
	for (i = 0; i < MOCK_MAX_PAGES; i++) {
		if (p->slots[i].in_use && p->slots[i].pa == pa) {
			assert(p->slots[i].va == va);
			free(va);
			p->slots[i].in_use = false;
			p->slots[i].va = NULL;
			p->slots[i].pa = 0;
			p->live_pages--;
			return;
		}
	}
	assert(!"double or unknown free in mock_free_page");
}

static void
mock_clflush(void *ctx, void *va, size_t len)
{
	struct mock_pool *p = (struct mock_pool *)ctx;
	assert(va != NULL && len > 0);
	p->clflush_calls++;
}


/* -------------------------------------------------------------------------- */
/* 1. CAP / ECAP & Fault Recording (FRCD) Decoding                            */
/* -------------------------------------------------------------------------- */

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
	assert(caps.max_domains == 256);
	assert(caps.rwbf);
	assert(caps.levels == 4);
	assert(caps.aw_code == VTD_CTX_AW_48BIT);
	assert(caps.mgaw == 48);
	assert(caps.fro_offset == 0x220);
	assert(caps.nfr == 2);
	assert(!caps.coherent);
	assert(caps.passthrough);
	assert(caps.snoop_control);
	assert(caps.iro_offset == 0x100);

	/* C4: Register window bounds validation */
	size_t reg_size = 0;
	assert(vtd_caps_required_reg_size(&caps, &reg_size));
	assert(reg_size == 4096);

	/* Extended FRO beyond 4 KiB requires multi-page mapping */
	struct vtd_caps big_caps = caps;
	big_caps.fro_offset = 0x1000;
	big_caps.nfr = 16;
	assert(vtd_caps_required_reg_size(&big_caps, &reg_size));
	assert(reg_size == 8192);

	/* Reject IRO/FRO overlapping core fixed regs (<0x40) or dead all-1s MMIO */
	struct vtd_caps bad_caps = caps;
	bad_caps.iro_offset = 0x020;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	bad_caps = caps;
	bad_caps.fro_offset = 0x030;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));
	/* QEMU intel-iommu uses IRO=0xA0 (valid!) */
	struct vtd_caps qemu_caps = caps;
	qemu_caps.iro_offset = 0x0A0;
	assert(vtd_caps_required_reg_size(&qemu_caps, &reg_size));
	assert(reg_size == 4096);
	bad_caps = caps;
	bad_caps.levels = 0;
	assert(!vtd_caps_required_reg_size(&bad_caps, &reg_size));

	/* 39-bit-only hardware selects 3-level SLPT */
	uint64_t cap39 = (1ULL << 9); /* SAGAW bit 1 only */
	vtd_decode_caps(cap39, 1ULL, &caps);
	assert(caps.levels == 3);
	assert(caps.aw_code == VTD_CTX_AW_39BIT);
	assert(caps.coherent);
	assert(vtd_caps_supports_level(&caps, 3));
	assert(!vtd_caps_supports_level(&caps, 4));
	assert(!vtd_caps_supports_level(&caps, 2));

	uint64_t cap48 = (1ULL << 10); /* 48-bit-only is not 39-bit support. */
	vtd_decode_caps(cap48, 1ULL, &caps);
	assert(vtd_caps_supports_level(&caps, 4));
	assert(!vtd_caps_supports_level(&caps, 3));
	/* Units with disjoint SAGAW support cannot share one VM domain. */
	assert(vtd_level_from_sagaw((uint8_t)((cap39 & cap48) >> 8)) == 0);

	/* FRCD fault record decoding */
	uint64_t frcd_lo = 0x0000000123456000ULL;
	uint64_t frcd_hi = (1ULL << 63) | (1ULL << 62) | (0x06ULL << 32)
		| vtd_make_bdf(1, 0, 0);
	struct vtd_fault_info fi;
	vtd_decode_frcd(frcd_lo, frcd_hi, &fi);
	assert(fi.valid);
	assert(fi.is_read);
	assert(fi.reason == 0x06);
	assert(fi.source_id == 0x0100);
	assert(fi.fault_addr == 0x0000000123456000ULL);

	printf("  [PASS] test_vtd_caps_and_fault_decode\n");
}


/* -------------------------------------------------------------------------- */
/* 2. ACPI DMAR Table Parser (Multi-DRHD + RMRR + Corruption Rejection)       */
/* -------------------------------------------------------------------------- */

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)(v & 0xFFFFFFFFULL));
	put32(p + 4, (uint32_t)(v >> 32));
}

static void
test_vtd_dmar_parser(void)
{
	uint8_t dmar[256];
	memset(dmar, 0, sizeof(dmar));

	/* Header (48 bytes) */
	memcpy(dmar, "DMAR", 4);
	dmar[36] = 38; /* HAW = 39 bits */
	dmar[37] = 1;  /* INTR_REMAP */

	size_t off = 48;

	/* DRHD 0: Dedicated Intel iGPU VT-d unit (00:02.0) */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 24); /* 16 + 8 byte endpoint scope */
	dmar[off + 4] = 0;         /* Not INCLUDE_PCI_ALL */
	put16(dmar + off + 6, 0);  /* Segment 0 */
	put64(dmar + off + 8, 0xFED90000ULL);
	dmar[off + 16 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 16 + 1] = 8;
	dmar[off + 16 + 5] = 0; /* bus 0 */
	dmar[off + 16 + 6] = 2; /* dev 2 */
	dmar[off + 16 + 7] = 0; /* func 0 */
	off += 24;

	/* DRHD 1: Main INCLUDE_PCI_ALL VT-d unit */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 16);
	dmar[off + 4] = VTD_DRHD_INCLUDE_ALL;
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0xFED91000ULL);
	off += 16;

	/* RMRR 0: iGPU stolen memory region */
	put16(dmar + off + 0, VTD_DMAR_TYPE_RMRR);
	put16(dmar + off + 2, 32);
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0x7B000000ULL);
	put64(dmar + off + 16, 0x7EFFFFFFULL);
	dmar[off + 24 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 24 + 1] = 8;
	dmar[off + 24 + 5] = 0;
	dmar[off + 24 + 6] = 2;
	dmar[off + 24 + 7] = 0;
	off += 32;

	put32(dmar + 4, (uint32_t)off);
	dmar[9] = (uint8_t)(0U - vtd_acpi_sum(dmar, off));

	struct vtd_dmar_info info;
	assert(vtd_parse_dmar(dmar, off, &info) == 0);
	assert(info.host_addr_width == 39);
	assert(info.drhd_count == 2);
	assert(info.rmrr_count == 1);
	assert(info.drhds[0].reg_base == 0xFED90000ULL);
	assert(info.drhds[1].reg_base == 0xFED91000ULL);
	assert(info.rmrrs[0].base_addr == 0x7B000000ULL);

	/* Explicit scope routes iGPU 00:02.0 -> DRHD 0; dGPU 01:00.0 -> DRHD 1 */
	assert(vtd_find_drhd_for_device(&info, 0, 0, 2, 0) == 0);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 0) == 1);
	assert(vtd_find_drhd_for_device(&info, 0, 1, 0, 1) == 1);
	assert(vtd_find_drhd_for_device(&info, 1, 0, 0, 0) == -1);

	/* Dedicated single-endpoint DRHD detection for Intel IGD without ECAP.PT */
	assert(vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 2, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[0], 0, 0, 3, 0));
	assert(!vtd_drhd_is_dedicated_device(&info.drhds[1], 0, 1, 0, 0));

	/* H2: RMRR detection identifies iGPU 00:02.0 but not dGPU 01:00.0 */
	assert(vtd_device_has_rmrr(&info, 0, 0, 2, 0));
	assert(!vtd_device_has_rmrr(&info, 0, 1, 0, 0));

	/* Bad checksum & truncated table rejected */
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off, &info) < 0);
	dmar[9] ^= 0xFFU;
	assert(vtd_parse_dmar(dmar, off - 4, &info) < 0);

	/* M4: Inverted RMRR (limit < base) rejected */
	uint8_t bad_rmrr[256];
	memcpy(bad_rmrr, dmar, off);
	put64(bad_rmrr + 48 + 24 + 16 + 8, 0x80000000ULL);
	put64(bad_rmrr + 48 + 24 + 16 + 16, 0x70000000ULL);
	bad_rmrr[9] = 0;
	bad_rmrr[9] = (uint8_t)(0U - vtd_acpi_sum(bad_rmrr, off));
	assert(vtd_parse_dmar(bad_rmrr, off, &info) < 0);

	/* M4: Multi-hop scope (slen=10, path_hops=2) must NOT match root-bus endpoint */
	uint8_t multihop[128];
	memset(multihop, 0, sizeof(multihop));
	memcpy(multihop, "DMAR", 4);
	multihop[36] = 38;
	size_t moff = 48;
	put16(multihop + moff + 0, VTD_DMAR_TYPE_DRHD);
	put16(multihop + moff + 2, 26); /* 16 + 10 byte 2-hop scope */
	multihop[moff + 4] = 0;
	put16(multihop + moff + 6, 0);
	put64(multihop + moff + 8, 0xFED90000ULL);
	multihop[moff + 16 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	multihop[moff + 16 + 1] = 10; /* 2 hops */
	multihop[moff + 16 + 5] = 0;
	multihop[moff + 16 + 6] = 1;  /* root port dev 1 */
	multihop[moff + 16 + 7] = 0;
	multihop[moff + 16 + 8] = 0;  /* downstream endpoint */
	multihop[moff + 16 + 9] = 0;
	moff += 26;
	put32(multihop + 4, (uint32_t)moff);
	multihop[9] = (uint8_t)(0U - vtd_acpi_sum(multihop, moff));
	assert(vtd_parse_dmar(multihop, moff, &info) == 0);
	assert(info.drhds[0].scope_count == 1);
	assert(info.drhds[0].scopes[0].path_hops == 2);
	assert(vtd_find_drhd_for_device(&info, 0, 0, 1, 0) == -1);

	printf("  [PASS] test_vtd_dmar_parser\n");
}


/* -------------------------------------------------------------------------- */
/* 3. Root / Context Entries & 4-Level / 3-Level SLPT Engine                  */
/* -------------------------------------------------------------------------- */

static void
test_vtd_slpt_4level_and_3level(void)
{
	/* Verify Root & Context encoding */
	struct vtd_root_entry re = vtd_encode_root_entry(0x00123000ULL);
	assert(re.lo == (0x00123000ULL | VTD_ROOT_PRESENT) && re.hi == 0);

	struct vtd_context_entry ce = vtd_encode_context_translated(
		0x00456000ULL, 7, VTD_CTX_AW_48BIT);
	assert(ce.lo == (0x00456000ULL | VTD_CTX_PRESENT));
	assert(ce.hi == ((7ULL << 8) | VTD_CTX_AW_48BIT));

	struct vtd_context_entry pt_ce = vtd_encode_context_passthrough(
		VTD_DOMAIN_ID_PASSTHROUGH, VTD_CTX_AW_48BIT);
	assert((pt_ce.lo & 0xFU) == (VTD_CTX_TT_PASSTHROUGH | VTD_CTX_PRESENT));

	/* 4-level (48-bit) SLPT test including high 64-bit IOVAs */
	struct mock_pool pool;
	memset(&pool, 0, sizeof(pool));
	pool.next_pa = 0x10000000ULL;

	struct vtd_page_ops ops = {
		.alloc_page = mock_alloc_page,
		.free_page = mock_free_page,
		.pa_to_va = mock_pa_to_va,
		.clflush = mock_clflush,
		.ctx = &pool,
	};

	struct vtd_slpt slpt;
	assert(vtd_slpt_init(&slpt, 4, true, &ops) == 0);
	assert(pool.live_pages == 1);

	const uint64_t test_iovas[4] = {
		0x0000000000100000ULL,	/* 1 MiB */
		0x00000000D0000000ULL,	/* BAR2 SHM at 3.25 GiB */
		0x0000000200004000ULL,	/* 8 GiB + 16 KiB */
		0x0000800000000000ULL,	/* 128 TiB (tests PML4 upper half) */
	};
	for (size_t i = 0; i < 4; i++) {
		uint64_t hpa = 0x80000000ULL + i * 0x100000ULL;
		assert(vtd_slpt_map_page(&slpt, test_iovas[i], hpa, true, true) == 0);
		uint64_t out_hpa = 0, out_flags = 0;
		assert(vtd_slpt_lookup(&slpt, test_iovas[i] + 0x123, &out_hpa, &out_flags));
		assert(out_hpa == hpa + 0x123);
		assert((out_flags & (VTD_SL_READ | VTD_SL_WRITE | VTD_SL_SNP))
			== (VTD_SL_READ | VTD_SL_WRITE | VTD_SL_SNP));
	}
	assert(slpt.mapped_pages == 4);
	assert(pool.clflush_calls > 0);

	/* Reject unaligned / out-of-range IOVAs */
	assert(vtd_slpt_map_page(&slpt, 0x1234, 0x1000, true, true) < 0);
	assert(vtd_slpt_map_page(&slpt, (1ULL << 48), 0x1000, true, true) < 0);

	/* Unmap one page and verify lookup fails */
	assert(vtd_slpt_unmap_page(&slpt, test_iovas[1]) == 0);
	assert(!vtd_slpt_lookup(&slpt, test_iovas[1], NULL, NULL));
	assert(slpt.mapped_pages == 3);

	/* Destroy must free every single page table page (0 leaks!) */
	vtd_slpt_destroy(&slpt);
	assert(pool.live_pages == 0);

	/* 3-level (39-bit) SLPT test */
	assert(vtd_slpt_init(&slpt, 3, false, &ops) == 0);
	assert(vtd_slpt_map_page(&slpt, 0x40000000ULL, 0x90000000ULL, true, false) == 0);
	assert(vtd_slpt_map_page(&slpt, (1ULL << 39), 0x1000, true, true) < 0);
	uint64_t hpa39 = 0, flags39 = 0;
	assert(vtd_slpt_lookup(&slpt, 0x40000000ULL, &hpa39, &flags39));
	assert(hpa39 == 0x90000000ULL && flags39 == VTD_SL_READ);
	vtd_slpt_destroy(&slpt);
	assert(pool.live_pages == 0);

	printf("  [PASS] test_vtd_slpt_4level_and_3level\n");
}


/* -------------------------------------------------------------------------- */
/* 4. Passthrough BAR & PCI Config Sanitization Validation                    */
/* -------------------------------------------------------------------------- */

static void
test_pt_bar_and_config_validation(void)
{
	struct nvmm_pt_bar_desc bars[6];
	memset(bars, 0, sizeof(bars));
	/* BAR0: 16 MiB non-prefetchable GPU registers */
	bars[0].hpa = 0xA0000000ULL;
	bars[0].size = 16ULL << 20;
	bars[0].flags = 0;
	/* BAR2: 256 MiB 64-bit prefetchable GPU VRAM */
	bars[2].hpa = 0x4000000000ULL;
	bars[2].size = 256ULL << 20;
	bars[2].flags = NVMM_PT_BAR_64BIT | NVMM_PT_BAR_PREFETCH;
	/* BAR4: I/O port BAR (must never be MMIO-mapped) */
	bars[4].hpa = 0xE000ULL;
	bars[4].size = 0x1000ULL;
	bars[4].flags = NVMM_PT_BAR_IO;

	bool is_pref = false;
	assert(nvmm_pt_validate_bar_range(bars, 0xA0000000ULL, 16ULL << 20, &is_pref));
	assert(!is_pref);
	assert(nvmm_pt_validate_bar_range(bars, 0x4000000000ULL, 256ULL << 20, &is_pref));
	assert(is_pref);

	/* Reject arbitrary host RAM, overflow, unaligned, out-of-bounds, and I/O BAR */
	assert(!nvmm_pt_validate_bar_range(bars, 0x00100000ULL, 4096, NULL));
	assert(!nvmm_pt_validate_bar_range(bars, 0xA0000000ULL, (16ULL << 20) + 4096, NULL));
	assert(!nvmm_pt_validate_bar_range(bars, 0xA0000100ULL, 4096, NULL));
	assert(!nvmm_pt_validate_bar_range(bars, 0xFFFFFFFFFFFFF000ULL, 8192, NULL));
	assert(!nvmm_pt_validate_bar_range(bars, 0xE000ULL, 4096, NULL));

	/* C2: Strict PCI config write allow-list (only 16-bit PCI Command at 0x04) */
	assert(!nvmm_pt_config_write_allowed(0x00, 4)); /* Vendor/Device ID */
	assert(nvmm_pt_config_write_allowed(0x04, 2));  /* 16-bit Command reg */
	assert(!nvmm_pt_config_write_allowed(0x04, 4)); /* 32-bit Command+Status blocked */
	assert(!nvmm_pt_config_write_allowed(0x04, 1)); /* 8-bit blocked */
	assert(!nvmm_pt_config_write_allowed(0x10, 4)); /* BAR0 */
	assert(!nvmm_pt_config_write_allowed(0x30, 4)); /* ROM BAR */
	assert(!nvmm_pt_config_write_allowed(0x50, 4)); /* MSI capability blocked */
	assert(!nvmm_pt_config_write_allowed(0x78, 2)); /* PCIe capability blocked */
	assert(!nvmm_pt_config_write_allowed(0x100, 4)); /* Ext cap blocked */
	assert(!nvmm_pt_config_write_allowed(4096, 4)); /* Out of range */

	/* C2: PCI Command sanitization forces INTx disable & clears I/O enable */
	uint16_t cmd = nvmm_pt_sanitize_pci_command(0x0000, 0xFFFF);
	assert(cmd == (0x0002U | 0x0004U | 0x0400U));
	cmd = nvmm_pt_sanitize_pci_command(0x0147, 0x0002);
	assert((cmd & 0x0001U) == 0);		/* I/O space forced off */
	assert((cmd & 0x0002U) != 0);		/* Memory space enabled */
	assert((cmd & 0x0004U) == 0);		/* Bus master cleared */
	assert((cmd & 0x0400U) != 0);		/* INTx disable forced on */
	assert((cmd & 0x0140U) == 0x0140U);	/* Host SERR/PERR preserved */

	/* M3: Guest MSI target address validation */
	assert(nvmm_pt_msi_addr_valid(0xFEE00000ULL));
	assert(nvmm_pt_msi_addr_valid(0xFEE0F00CULL));
	assert(!nvmm_pt_msi_addr_valid(0xFEE00001ULL)); /* Unaligned */
	assert(!nvmm_pt_msi_addr_valid(0xFEC00000ULL)); /* IOAPIC, not LAPIC */
	assert(!nvmm_pt_msi_addr_valid(0x1FEE00000ULL)); /* Above 32-bit LAPIC */
	assert(!nvmm_pt_msi_addr_valid(0x0ULL));

	printf("  [PASS] test_pt_bar_and_config_validation\n");
}


/* -------------------------------------------------------------------------- */
/* 5. H1 Regression: PA -> VA Linear-Probing Hash Table Backward-Shift Delete */
/* -------------------------------------------------------------------------- */

static void
test_vtd_pa_table_collision_delete(void)
{
	/* Use tiny 16-slot table and find 6 PAs that hash to the SAME bucket */
	const uint32_t cap = 16;
	struct vtd_pa_slot slots[16];
	memset(slots, 0, sizeof(slots));

	uint64_t colliding_pas[6];
	uint32_t found = 0;
	uint32_t target_bucket = 14; /* Forces wraparound across 15 -> 0 -> 1 */
	for (uint64_t pg = 1; found < 6; pg++) {
		uint64_t pa = pg << VTD_PAGE_SHIFT;
		if (vtd_pa_hash(pa, cap) == target_bucket)
			colliding_pas[found++] = pa;
	}

	for (uint32_t i = 0; i < 6; i++) {
		assert(vtd_pa_table_insert(slots, cap, colliding_pas[i],
			(void *)(uintptr_t)(0x10000 + i), (int64_t)(100 + i)));
	}

	/* Delete first and middle colliding entries; remaining MUST stay reachable */
	int64_t cookie = -1;
	assert(vtd_pa_table_remove(slots, cap, colliding_pas[0], &cookie));
	assert(cookie == 100);
	assert(vtd_pa_table_lookup(slots, cap, colliding_pas[0]) == NULL);

	assert(vtd_pa_table_remove(slots, cap, colliding_pas[2], &cookie));
	assert(cookie == 102);
	assert(vtd_pa_table_lookup(slots, cap, colliding_pas[2]) == NULL);

	for (uint32_t i = 0; i < 6; i++) {
		if (i == 0 || i == 2)
			continue;
		assert(vtd_pa_table_lookup(slots, cap, colliding_pas[i])
			== (void *)(uintptr_t)(0x10000 + i));
	}

	/* Delete all remaining and verify table is completely empty */
	for (uint32_t i = 0; i < 6; i++) {
		if (i == 0 || i == 2)
			continue;
		assert(vtd_pa_table_remove(slots, cap, colliding_pas[i], &cookie));
		assert(cookie == (int64_t)(100 + i));
	}
	for (uint32_t i = 0; i < cap; i++)
		assert(slots[i].va == NULL);

	printf("  [PASS] test_vtd_pa_table_collision_delete\n");
}


static void
test_igd_pre_bind_restore(void)
{
	uint32_t regs[NVMM_IGD_PIPE_COUNT * NVMM_IGD_PIPE_STRIDE / 4] = {0};
	const uint32_t pipe_b = NVMM_IGD_PIPE_STRIDE / 4;
	const uint32_t pipe_c = pipe_b * 2;
	regs[NVMM_IGD_PLANE_CTL / 4] = NVMM_IGD_PLANE_ENABLED | 0x12000U;
	regs[NVMM_IGD_PLANE_SURF / 4] = 0x234000U;
	regs[pipe_b + NVMM_IGD_CURSOR_CTL / 4] = 0x23U;
	regs[pipe_b + NVMM_IGD_CURSOR_BASE / 4] = 0x678000U;
	regs[pipe_c + NVMM_IGD_PLANE_CTL / 4] = UINT32_MAX;
	regs[pipe_c + NVMM_IGD_CURSOR_CTL / 4] = UINT32_MAX;
	uint32_t original[sizeof(regs) / sizeof(regs[0])];
	memcpy(original, regs, sizeof(regs));

	struct nvmm_igd_display_state state;
	assert(nvmm_igd_quiesce(regs, &state));
	assert(state.planes == 1 && state.cursors == 2);
	assert(regs[NVMM_IGD_PLANE_CTL / 4] == 0x12000U);
	assert(regs[NVMM_IGD_PLANE_SURF / 4] == 0);
	assert(regs[pipe_b + NVMM_IGD_CURSOR_CTL / 4] == 0);
	assert(regs[pipe_b + NVMM_IGD_CURSOR_BASE / 4] == 0);
	assert(regs[pipe_c + NVMM_IGD_PLANE_CTL / 4] == UINT32_MAX);
	assert(regs[pipe_c + NVMM_IGD_CURSOR_CTL / 4] == UINT32_MAX);
	nvmm_igd_restore(regs, &state);
	assert(memcmp(original, regs, sizeof(regs)) == 0);
	puts("  [PASS] test_igd_pre_bind_restore");
}


int
main(void)
{
	printf("Running NVMM Intel VT-d & VFIO-lite passthrough tests...\n");
	test_vtd_caps_and_fault_decode();
	test_vtd_dmar_parser();
	test_vtd_slpt_4level_and_3level();
	test_pt_bar_and_config_validation();
	test_vtd_pa_table_collision_delete();
	test_igd_pre_bind_restore();
	printf("All Intel VT-d & VFIO-lite tests PASSED!\n");
	return 0;
}
