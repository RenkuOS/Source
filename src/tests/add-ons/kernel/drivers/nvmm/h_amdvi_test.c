/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Host unit tests for AMD-Vi (IVRS) pure specification logic:
 *   - ACPI IVRS parser (IVHD 0x10/0x11/0x40 deduplication, ranges, aliases, IVMD)
 *   - 256-bit Device Table Entry (DTE) Pass-Through and Translated encoding
 *   - 4-level (48-bit) AMD-Vi I/O Page Table map/lookup/unmap/reclamation
 *   - 128-bit Command Buffer encoders & Event Log decoder
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_amdvi_logic.h"

/* -------------------------------------------------------------------------- */
/* Synthetic Physical Page Allocator for IOPT Tests                           */
/* -------------------------------------------------------------------------- */

#define MAX_TEST_PAGES 512

struct test_page_pool {
	uint64_t next_pa;
	uint64_t pas[MAX_TEST_PAGES];
	void *vas[MAX_TEST_PAGES];
	uint32_t count;
	uint32_t live;
	uint32_t flush_calls;
};

static int
test_alloc_page(void *ctx, uint64_t *pa_out, void **va_out)
{
	struct test_page_pool *p = (struct test_page_pool *)ctx;
	if (p->count >= MAX_TEST_PAGES)
		return -12;
	void *va = calloc(1, AMDVI_PAGE_SIZE);
	if (va == NULL)
		return -12;
	uint64_t pa = p->next_pa;
	p->next_pa += AMDVI_PAGE_SIZE;
	p->pas[p->count] = pa;
	p->vas[p->count] = va;
	p->count++;
	p->live++;
	*pa_out = pa;
	*va_out = va;
	return 0;
}

static void
test_free_page(void *ctx, uint64_t pa, void *va)
{
	struct test_page_pool *p = (struct test_page_pool *)ctx;
	for (uint32_t i = 0; i < p->count; i++) {
		if (p->vas[i] != NULL && p->pas[i] == pa) {
			assert(p->vas[i] == va);
			free(p->vas[i]);
			p->vas[i] = NULL;
			p->pas[i] = 0;
			assert(p->live > 0);
			p->live--;
			return;
		}
	}
	assert(!"test_free_page: unknown PA");
}

static void *
test_pa_to_va(void *ctx, uint64_t pa)
{
	struct test_page_pool *p = (struct test_page_pool *)ctx;
	for (uint32_t i = 0; i < p->count; i++) {
		if (p->vas[i] != NULL && p->pas[i] == pa)
			return p->vas[i];
	}
	return NULL;
}

static void
test_clflush(void *ctx, void *va, size_t len)
{
	struct test_page_pool *p = (struct test_page_pool *)ctx;
	(void)va;
	(void)len;
	p->flush_calls++;
}

static void
wr16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
wr64(uint8_t *p, uint64_t v)
{
	wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
	wr32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFULL));
}

static void
finalize_acpi_csum(uint8_t *tbl, uint32_t len)
{
	wr32(tbl + 4, len);
	tbl[9] = 0;
	uint8_t sum = 0;
	for (uint32_t i = 0; i < len; i++)
		sum = (uint8_t)(sum + tbl[i]);
	tbl[9] = (uint8_t)(0U - sum);
}

/* -------------------------------------------------------------------------- */
/* Test 1: ACPI IVRS Parsing, IVHD Deduplication, Aliases, IVMD               */
/* -------------------------------------------------------------------------- */

static void
test_ivrs_parser(void)
{
	uint8_t buf[512];
	memset(buf, 0, sizeof(buf));
	memcpy(buf, "IVRS", 4);
	buf[8] = 2;
	/* IVinfo: PA=48 (bits 14:8), VA=48 (bits 21:15), ATS_RESERVED=1 */
	uint32_t ivinfo = (48U << 8) | (48U << 15) | 0x00400000U;
	wr32(buf + 36, ivinfo);

	size_t off = AMDVI_IVRS_HDR_SIZE;

	/* Subtable 1: Legacy IVHD 0x10 for mmio 0xFED80000 (24B hdr + 4B ALL) */
	uint8_t *s1 = buf + off;
	s1[0] = AMDVI_IVRS_TYPE_IVHD_10;
	s1[1] = 0x11;
	wr16(s1 + 2, 28);
	wr16(s1 + 4, amdvi_make_devid(0, 0, 2));
	wr16(s1 + 6, 0x40);
	wr64(s1 + 8, 0x00000000FED80000ULL);
	wr16(s1 + 16, 0);
	s1[24] = AMDVI_IVHD_DE_ALL;
	off += 28;

	/* Subtable 2: Newer IVHD 0x40 for SAME mmio 0xFED80000 (must override 0x10!)
	 * 40B hdr + START(00:01.0) 4B + END(00:1F.7) 4B + SELECT(11:00.0) 4B
	 *         + ALIAS_SELECT(05:00.0 -> 04:00.0) 8B = 60B */
	uint8_t *s2 = buf + off;
	s2[0] = AMDVI_IVRS_TYPE_IVHD_40;
	s2[1] = 0x15;
	wr16(s2 + 2, 60);
	wr16(s2 + 4, amdvi_make_devid(0, 0, 2));
	wr16(s2 + 6, 0x40);
	wr64(s2 + 8, 0x00000000FED80000ULL);
	wr16(s2 + 16, 0);
	wr64(s2 + 24, 0x0000000000000440ULL); /* EFR image */
	uint8_t *de = s2 + 40;
	de[0] = AMDVI_IVHD_DE_START;
	wr16(de + 1, amdvi_make_devid(0, 1, 0));
	de += 4;
	de[0] = AMDVI_IVHD_DE_END;
	wr16(de + 1, amdvi_make_devid(0, 0x1F, 7));
	de += 4;
	de[0] = AMDVI_IVHD_DE_SELECT;
	wr16(de + 1, amdvi_make_devid(0x11, 0, 0));
	de += 4;
	de[0] = AMDVI_IVHD_DE_ALIAS_SELECT;
	wr16(de + 1, amdvi_make_devid(0x05, 0, 0));
	wr16(de + 5, amdvi_make_devid(0x04, 0, 0));
	off += 60;

	/* Subtable 3: IVMD 0x21 (single device 00:14.0 excluded) = 32B */
	uint8_t *s3 = buf + off;
	s3[0] = AMDVI_IVRS_TYPE_IVMD_SPEC;
	s3[1] = 0x07;
	wr16(s3 + 2, 32);
	wr16(s3 + 4, amdvi_make_devid(0, 0x14, 0));
	wr64(s3 + 16, 0x000000007F000000ULL);
	wr64(s3 + 24, 0x0000000000100000ULL);
	off += 32;

	finalize_acpi_csum(buf, (uint32_t)off);

	struct amdvi_ivrs_info info;
	assert(amdvi_parse_ivrs(buf, off, &info) == 0);
	assert(info.pa_size == 48);
	assert(info.va_size == 48);
	assert(info.ats_reserved);
	assert(info.ivhd_count == 1); /* 0x40 deduplicated over 0x10 */
	assert(info.ivhds[0].ivhd_type == AMDVI_IVRS_TYPE_IVHD_40);
	assert(info.ivhds[0].mmio_base == 0xFED80000ULL);
	assert(info.ivhds[0].range_count == 3);
	assert(info.ivmd_count == 1);

	/* Device lookup: AMD Raphael iGPU at 11:00.0 */
	uint16_t eff = 0;
	assert(amdvi_find_ivhd_for_device(&info, 0, 0x11, 0, 0, &eff) == 0);
	assert(eff == amdvi_make_devid(0x11, 0, 0));

	/* Aliased device 05:00.0 -> effective 04:00.0 */
	assert(amdvi_find_ivhd_for_device(&info, 0, 0x05, 0, 0, &eff) == 0);
	assert(eff == amdvi_make_devid(0x04, 0, 0));

	/* Uncovered device 20:00.0 */
	assert(amdvi_find_ivhd_for_device(&info, 0, 0x20, 0, 0, &eff) == -1);

	/* IVMD check */
	assert(amdvi_device_has_ivmd(&info, 0, 0x14, 0));
	assert(!amdvi_device_has_ivmd(&info, 0x11, 0, 0));
	assert(amdvi_requester_has_ivmd(&info, 0x05, 0, 0,
		amdvi_make_devid(0, 0x14, 0)));
	assert(amdvi_requester_has_ivmd(&info, 0, 0x14, 0,
		amdvi_make_devid(0x04, 0, 0)));
	assert(!amdvi_requester_has_ivmd(&info, 0x05, 0, 0,
		amdvi_make_devid(0x04, 0, 0)));

	/* Corrupt checksum must fail */
	buf[9] ^= 0x55U;
	assert(amdvi_parse_ivrs(buf, off, &info) != 0);

	printf("[PASS] test_ivrs_parser\n");
}

/* -------------------------------------------------------------------------- */
/* Test 2: 256-bit Device Table Entry Encoding                                */
/* -------------------------------------------------------------------------- */

static void
test_dte_encoding(void)
{
	struct amdvi_dte pt = amdvi_encode_dte_passthrough(AMDVI_DOMAIN_ID_PASSTHROUGH);
	assert((pt.q[0] & (AMDVI_DTE0_V | AMDVI_DTE0_TV)) ==
		(AMDVI_DTE0_V | AMDVI_DTE0_TV));
	assert((pt.q[0] & AMDVI_DTE0_MODE_MASK) == AMDVI_DTE0_MODE_PASSTHROUGH);
	assert((pt.q[0] & (AMDVI_DTE0_IR | AMDVI_DTE0_IW)) ==
		(AMDVI_DTE0_IR | AMDVI_DTE0_IW));
	assert(!amdvi_dte_is_translated(&pt));
	assert(amdvi_dte_domain_id(&pt) == AMDVI_DOMAIN_ID_PASSTHROUGH);

	uint64_t root_pa = 0x0000000123456000ULL;
	struct amdvi_dte tr = amdvi_encode_dte_translated(root_pa, 42);
	assert(amdvi_dte_is_translated(&tr));
	assert((tr.q[0] & AMDVI_DTE0_MODE_MASK) == AMDVI_DTE0_MODE_4LEVEL);
	assert((tr.q[0] & AMDVI_DTE0_PTROOT_MASK) == root_pa);
	assert(amdvi_dte_domain_id(&tr) == 42);

	printf("[PASS] test_dte_encoding\n");
}

/* -------------------------------------------------------------------------- */
/* Test 3: 4-Level (48-bit) AMD-Vi I/O Page Table                             */
/* -------------------------------------------------------------------------- */

static void
test_iopt_4level(void)
{
	struct test_page_pool pool;
	memset(&pool, 0, sizeof(pool));
	pool.next_pa = 0x10000000ULL;

	struct amdvi_page_ops ops = {
		.alloc_page = test_alloc_page,
		.free_page = test_free_page,
		.pa_to_va = test_pa_to_va,
		.clflush = test_clflush,
		.ctx = &pool,
	};

	struct amdvi_iopt pt;
	assert(amdvi_iopt_init(&pt, true, &ops) == 0);
	assert(pt.table_pages == 1);
	assert(pool.live == 1);

	/* Map low GPA, 3 GiB GPA, and high 47-bit GPA */
	uint64_t gpas[3] = {
		0x0000000000100000ULL,
		0x00000000C0001000ULL,
		0x00007FFFFF000000ULL,
	};
	uint64_t hpas[3] = {
		0x0000000200000000ULL,
		0x0000000200001000ULL,
		0x0000000345678000ULL,
	};

	for (int i = 0; i < 3; i++) {
		assert(amdvi_iopt_map_page(&pt, gpas[i], hpas[i],
			true, i != 1) == 0);
	}
	assert(pt.mapped_pages == 3);

	for (int i = 0; i < 3; i++) {
		uint64_t out_hpa = 0, out_pte = 0;
		assert(amdvi_iopt_lookup(&pt, gpas[i] + 0x234ULL,
			&out_hpa, &out_pte) == 0);
		assert(out_hpa == hpas[i] + 0x234ULL);
		assert((out_pte & AMDVI_PTE_PR) != 0);
		assert((out_pte & AMDVI_PTE_NEXT_MASK) == 0); /* leaf NextLevel=0 */
		assert((out_pte & AMDVI_PTE_IR) != 0);
		assert(((out_pte & AMDVI_PTE_IW) != 0) == (i != 1));
		assert((out_pte & AMDVI_PTE_FC) != 0);
	}

	/* Reject unaligned, zero-perm, and >= 48-bit GPAs */
	assert(amdvi_iopt_map_page(&pt, 0x1001ULL, 0x2000ULL, true, true) != 0);
	assert(amdvi_iopt_map_page(&pt, 0x1000ULL, 0x2000ULL, false, false) != 0);
	assert(amdvi_iopt_map_page(&pt, 1ULL << 48, 0x2000ULL, true, true) != 0);

	/* Clear leaves without freeing intermediate tables that may still be
	 * cached by a requester; the confirmed domain teardown reclaims them. */
	uint64_t retained_tables = pt.table_pages;
	assert(retained_tables > 1);
	for (int i = 0; i < 3; i++) {
		assert(amdvi_iopt_unmap_page(&pt, gpas[i]) == 0);
		assert(amdvi_iopt_lookup(&pt, gpas[i], NULL, NULL) != 0);
	}
	assert(pt.mapped_pages == 0);
	assert(pt.table_pages == retained_tables);
	assert(pool.live == retained_tables);

	amdvi_iopt_destroy(&pt);
	assert(pt.table_pages == 0);
	assert(pool.live == 0);
	assert(pool.flush_calls > 0);

	printf("[PASS] test_iopt_4level\n");
}

/* -------------------------------------------------------------------------- */
/* Test 4: Command Buffer Encoders & Event Log Decoder                        */
/* -------------------------------------------------------------------------- */

static void
test_cmd_and_event(void)
{
	/* Ring wraparound across 4 KiB (256 x 16B) */
	uint32_t off = 0;
	for (uint32_t i = 0; i < AMDVI_RING_ENTRIES; i++)
		off = amdvi_ring_next_offset(off);
	assert(off == 0);

	struct amdvi_cmd c_wait = amdvi_cmd_completion_wait(0x12345008ULL, 99, true, true);
	assert(((c_wait.q[0] >> 60) & 0xFU) == AMDVI_CMD_COMPLETION_WAIT);
	assert((c_wait.q[0] & 0x5ULL) == 0x5ULL); /* s=1, f=1 */
	assert((c_wait.q[0] & 0x000FFFFFFFFFFFF8ULL) == 0x12345008ULL);
	assert(c_wait.q[1] == 99);

	struct amdvi_cmd c_dte = amdvi_cmd_inv_devtab_entry(0x1100U);
	assert(((c_dte.q[0] >> 60) & 0xFU) == AMDVI_CMD_INV_DEVTAB_ENTRY);
	assert((c_dte.q[0] & 0xFFFFU) == 0x1100U);

	struct amdvi_cmd c_pg = amdvi_cmd_inv_iommu_pages(7, 0, true, true);
	assert(((c_pg.q[0] >> 60) & 0xFU) == AMDVI_CMD_INV_IOMMU_PAGES);
	assert(((c_pg.q[0] >> 32) & 0xFFFFU) == 7U);
	assert(c_pg.q[1] == 0x7FFFFFFFFFFFF003ULL);

	struct amdvi_cmd c_all = amdvi_cmd_inv_iommu_all();
	assert(((c_all.q[0] >> 60) & 0xFU) == AMDVI_CMD_INV_IOMMU_ALL);

	/* Decode synthetic IO_PAGE_FAULT event */
	struct amdvi_event raw;
	raw.q[0] = ((uint64_t)AMDVI_EVT_IO_PAGE_FAULT << 60)
		| (1ULL << 56)	/* PR=1 */
		| (1ULL << 53)	/* RW=1 (write) */
		| (9ULL << 32)	/* DomainID=9 */
		| (uint64_t)amdvi_make_devid(0x11, 0, 0);
	raw.q[1] = 0x00000000DEADB000ULL;

	struct amdvi_event_decoded ev;
	amdvi_decode_event(&raw, &ev);
	assert(ev.code == AMDVI_EVT_IO_PAGE_FAULT);
	assert(ev.devid == amdvi_make_devid(0x11, 0, 0));
	assert(ev.domain_id == 9);
	assert(ev.is_write);
	assert(ev.is_present);
	assert(!ev.is_interrupt);
	assert(ev.address == 0xDEADB000ULL);

	printf("[PASS] test_cmd_and_event\n");
}

int
main(void)
{
	test_ivrs_parser();
	test_dte_encoding();
	test_iopt_4level();
	test_cmd_and_event();
	printf("All AMD-Vi (IVRS) unit tests PASSED!\n");
	return 0;
}
