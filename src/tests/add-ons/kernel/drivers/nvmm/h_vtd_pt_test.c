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



int
main(void)
{
	puts("Running Intel VT-d SLPT, PA table, and passthrough logic tests...");
	test_vtd_slpt_4level_and_3level();
	test_pt_bar_and_config_validation();
	test_vtd_pa_table_collision_delete();
	puts("ALL VT-D SLPT/PT UNIT TESTS PASSED!");
	return 0;
}
