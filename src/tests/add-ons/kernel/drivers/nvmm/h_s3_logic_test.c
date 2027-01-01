/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2027 RenkuOS Contributors
 * All rights reserved.
 *
 * Host unit tests for NVMM S3 quiescing and passthrough PCI/MSI save/restore
 * decision logic.
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../../../add-ons/kernel/drivers/nvmm/nvmm_s3_logic.h"

static void
test_can_quiesce(void)
{
	assert(nvmm_s3_can_quiesce(0, true) == 0);
	assert(nvmm_s3_can_quiesce(1, true) == EBUSY);
	assert(nvmm_s3_can_quiesce(4, true) == EBUSY);
	assert(nvmm_s3_can_quiesce(0, false) == 0);
	assert(nvmm_s3_can_quiesce(2, false) == 0);
	printf("  [PASS] can_quiesce\n");
}

static void
test_all_quiesced(void)
{
	assert(nvmm_s3_all_quiesced(0x0U, 0x0U));
	assert(nvmm_s3_all_quiesced(0x1U, 0x1U));
	assert(!nvmm_s3_all_quiesced(0x1U, 0x0U));
	assert(nvmm_s3_all_quiesced(0x5U, 0x5U));
	assert(!nvmm_s3_all_quiesced(0x5U, 0x1U));
	assert(nvmm_s3_all_quiesced(0x5U, 0xFU));

	/* Multi-word test covering NVMM_MAX_MACHINES=128 (slot 0 vs slot 64). */
	uint64_t present[2] = { 1ULL, 1ULL };
	uint64_t quiesced[2] = { 1ULL, 0ULL };
	assert(!nvmm_s3_all_quiesced_words(present, quiesced, 2));
	quiesced[1] = 1ULL;
	assert(nvmm_s3_all_quiesced_words(present, quiesced, 2));
	assert(!nvmm_s3_all_quiesced_words(NULL, quiesced, 2));
	printf("  [PASS] all_quiesced\n");
}

static void
test_vcpu_run_allowed(void)
{
	assert(nvmm_s3_vcpu_run_allowed(false));
	assert(!nvmm_s3_vcpu_run_allowed(true));
	printf("  [PASS] vcpu_run_allowed\n");
}

static void
test_msi_restore_plan(void)
{
	struct nvmm_s3_msi_state st;
	memset(&st, 0, sizeof(st));
	st.cap_off = 0x90;
	st.ctrl = 0x0081; /* 64-bit capable + enable */
	st.addr_lo = 0xFEE00000U;
	st.addr_hi = 0x00000000U;
	st.data = 0x41;

	struct nvmm_s3_msi_write ops[5];
	size_t n = nvmm_s3_build_msi_restore_ops(&st, ops, 5);
	assert(n == 5);
	/* Disable MSI first, then Addr Lo/Hi + Data, Control with enable LAST. */
	assert(ops[0].offset == 0x90 + 0x02 && ops[0].size == 2 && ops[0].value == 0x0080);
	assert(ops[1].offset == 0x90 + 0x04 && ops[1].size == 4 && ops[1].value == 0xFEE00000U);
	assert(ops[2].offset == 0x90 + 0x08 && ops[2].size == 4 && ops[2].value == 0x00000000U);
	assert(ops[3].offset == 0x90 + 0x0C && ops[3].size == 2 && ops[3].value == 0x41);
	assert(ops[4].offset == 0x90 + 0x02 && ops[4].size == 2 && ops[4].value == 0x0081);

	/* 32-bit MSI layout (bit 7 = 0). */
	st.ctrl = 0x0001;
	n = nvmm_s3_build_msi_restore_ops(&st, ops, 5);
	assert(n == 4);
	assert(ops[0].offset == 0x90 + 0x02 && ops[0].size == 2 && ops[0].value == 0x0000);
	assert(ops[1].offset == 0x90 + 0x04 && ops[1].size == 4 && ops[1].value == 0xFEE00000U);
	assert(ops[2].offset == 0x90 + 0x08 && ops[2].size == 2 && ops[2].value == 0x41);
	assert(ops[3].offset == 0x90 + 0x02 && ops[3].size == 2 && ops[3].value == 0x0001);

	/* Insufficient capacity, link-down 0xFFFF, and wraparound offsets rejected. */
	assert(nvmm_s3_build_msi_restore_ops(&st, ops, 3) == 0);
	st.ctrl = 0xFFFF;
	assert(nvmm_s3_build_msi_restore_ops(&st, ops, 5) == 0);
	st.ctrl = 0x0081;
	st.cap_off = 0xF4; /* 0xF4 + 14 > 256 */
	assert(nvmm_s3_build_msi_restore_ops(&st, ops, 5) == 0);
	st.cap_off = 0x3C; /* < 0x40 */
	assert(nvmm_s3_build_msi_restore_ops(&st, ops, 5) == 0);
	st.cap_off = 0x91; /* unaligned */
	assert(nvmm_s3_build_msi_restore_ops(&st, ops, 5) == 0);
	printf("  [PASS] msi_restore_plan\n");
}

int
main(void)
{
	printf("[TEST] NVMM S3 logic\n");
	test_can_quiesce();
	test_all_quiesced();
	test_vcpu_run_allowed();
	test_msi_restore_plan();
	printf("=== NVMM_S3_LOGIC_TEST_PASS ===\n");
	return 0;
}
