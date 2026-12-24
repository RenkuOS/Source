/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmm_irqchip_logic.h"


static uint32_t
read_reg32(const uint8_t *regs, uint32_t off)
{
	uint32_t v = 0;
	memcpy(&v, &regs[off], sizeof(v));
	return v;
}


static void
test_vlapic_logic(void)
{
	/* TDCR divisor decoding */
	assert(nvmm_vlapic_tdcr_divisor(0x0) == 2);
	assert(nvmm_vlapic_tdcr_divisor(0x1) == 4);
	assert(nvmm_vlapic_tdcr_divisor(0x2) == 8);
	assert(nvmm_vlapic_tdcr_divisor(0x3) == 16);
	assert(nvmm_vlapic_tdcr_divisor(0x8) == 32);
	assert(nvmm_vlapic_tdcr_divisor(0x9) == 64);
	assert(nvmm_vlapic_tdcr_divisor(0xA) == 128);
	assert(nvmm_vlapic_tdcr_divisor(0xB) == 1);

	/* Highest bit scan including bit 31 (vectors 31, 63, 255) without UB */
	uint32_t words[8];
	memset(words, 0, sizeof(words));
	assert(nvmm_vlapic_find_highest_vector(words, true) == 0);
	words[0] = (1U << 5); /* vector < 16 ignored for external IRR */
	assert(nvmm_vlapic_find_highest_vector(words, true) == 0);
	assert(nvmm_vlapic_find_highest_vector(words, false) == 5);
	words[0] |= (1U << 31);
	assert(nvmm_vlapic_find_highest_vector(words, true) == 31);
	words[7] = (1U << 31);
	assert(nvmm_vlapic_find_highest_vector(words, true) == 255);

	/* TMCCT countdown: one-shot, periodic, zero, and >10h elapsed (no overflow) */
	assert(nvmm_vlapic_tmcct_remaining(0, 1, false, 100) == 0);
	assert(nvmm_vlapic_tmcct_remaining(1000000, 1, false, 250) == 750000);
	assert(nvmm_vlapic_tmcct_remaining(1000000, 1, false, 2000) == 0);
	assert(nvmm_vlapic_tmcct_remaining(1000000, 1, true, 1250) == 750000);
	/* 10 hours = 36,000,000,000 us -> must not overflow uint64_t */
	uint32_t rem = nvmm_vlapic_tmcct_remaining(1000000, 16, true,
	    36000000000ULL);
	assert(rem > 0 && rem <= 1000000);
}


static void
test_vmx_irq_state_logic(void)
{
	/* Exception pending must NOT be overwritten by deferred IRQ */
	assert(!nvmm_vmx_can_deliver_deferred_irq(true, true, true));
	assert(!nvmm_vmx_can_deliver_deferred_irq(false, false, true));
	assert(!nvmm_vmx_can_deliver_deferred_irq(false, true, false));
	assert(nvmm_vmx_can_deliver_deferred_irq(false, true, true));

	/* vLAPIC accept only fires when intr came from vLAPIC and didn't fail IDT vectoring */
	assert(nvmm_vmx_should_accept_vlapic_irq(true, true, false));
	assert(!nvmm_vmx_should_accept_vlapic_irq(true, false, false)); /* PIC ExtINT! */
	assert(!nvmm_vmx_should_accept_vlapic_irq(true, true, true));   /* IDT vectored */
	assert(!nvmm_vmx_should_accept_vlapic_irq(false, true, false));

	/* HLT wakeup parity: resume when IF=1 and deferred/virq or IRR pending */
	assert(!nvmm_hlt_should_resume(false, true, true));
	assert(!nvmm_hlt_should_resume(true, false, false));
	assert(nvmm_hlt_should_resume(true, true, false));
	assert(nvmm_hlt_should_resume(true, false, true));
	assert(nvmm_hlt_should_resume(true, true, true));
}


static void
test_vlapic_reset_and_msi_logic(void)
{
	/* Per-vCPU VLAPIC architectural reset state */
	for (uint32_t cpuid = 0; cpuid < 4U; cpuid++) {
		uint8_t regs[4096];
		memset(regs, 0, sizeof(regs));
		nvmm_vlapic_init_regs(regs, cpuid);

		assert(read_reg32(regs, NVMM_VLAPIC_REG_ID) == (cpuid << 24));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_VER) == 0x00050014U);
		assert(read_reg32(regs, NVMM_VLAPIC_REG_DFR) == 0xFFFFFFFFU);
		assert(read_reg32(regs, NVMM_VLAPIC_REG_SVR) == 0x000000FFU);
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_TIMER) == (1U << 16));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_THERM) == (1U << 16));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_PERF) == (1U << 16));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_LINT0) == (1U << 16));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_LINT1) == (1U << 16));
		assert(read_reg32(regs, NVMM_VLAPIC_REG_LVT_ERROR) == (1U << 16));
	}

	/* MSI physical unicast: Fixed (0), dest_id=2, vector=0x45 */
	struct nvmm_msi_decoded msi;
	bool bad_addr = false;
	assert(nvmm_msi_decode(0xFEE02000ULL, 0x00000045U, &msi, &bad_addr));
	assert(!bad_addr);
	assert(msi.dest_id == 2U && msi.dest_mode == 0U &&
	    msi.vector == 0x45U && msi.delivery_mode == 0U);
	assert(!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 0U));
	assert(!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 1U));
	assert(nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 2U));
	assert(!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 3U));

	/* MSI physical broadcast: dest_id=0xFF */
	assert(nvmm_msi_decode(0xFEEFF000ULL, 0x00000046U, &msi, &bad_addr));
	assert(!bad_addr && msi.dest_id == 0xFFU && msi.dest_mode == 0U);
	for (uint32_t c = 0; c < 4U; c++)
		assert(nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, c));

	/* MSI logical flat destination mode (bit 2 = 1): Lowest Priority (1), mask=0x0A */
	assert(nvmm_msi_decode(0xFEE0A004ULL, 0x00000150U, &msi, &bad_addr));
	assert(!bad_addr);
	assert(msi.dest_id == 0x0AU && msi.dest_mode == 1U &&
	    msi.vector == 0x50U && msi.delivery_mode == 1U);
	assert(!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 0U));
	assert(nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 1U));
	assert(!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 2U));
	assert(nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, 3U));

	/* Invalid MSI address prefixes (including non-zero upper 32 bits) */
	assert(!nvmm_msi_decode(0xFEC00000ULL, 0x45U, &msi, &bad_addr));
	assert(bad_addr);
	assert(!nvmm_msi_decode(0x00000000ULL, 0x45U, &msi, &bad_addr));
	assert(bad_addr);
	assert(!nvmm_msi_decode(0xFEF00000ULL, 0x45U, &msi, &bad_addr));
	assert(bad_addr);
	assert(!nvmm_msi_decode(0x00000001FEE00000ULL, 0x45U, &msi, &bad_addr));
	assert(bad_addr);

	/* Vector < 16 rejected (valid address prefix, not bad_addr) */
	assert(!nvmm_msi_decode(0xFEE00000ULL, 0x00U, &msi, &bad_addr));
	assert(!bad_addr);
	assert(!nvmm_msi_decode(0xFEE00000ULL, 0x0FU, &msi, &bad_addr));
	assert(!bad_addr);
	assert(nvmm_msi_decode(0xFEE00000ULL, 0x10U, &msi, &bad_addr));
	assert(!bad_addr && msi.vector == 0x10U);

	/* Delivery mode filtering: only Fixed (0) and Lowest Priority (1) deliverable */
	for (uint32_t dm = 0; dm < 8U; dm++) {
		uint32_t data = (dm << 8) | 0x60U;
		bool ok = nvmm_msi_decode(0xFEE00000ULL, data, &msi, &bad_addr);
		assert(!bad_addr);
		assert(ok == (dm == 0U || dm == 1U));
	}
}


static void
test_vlapic_tsc_deadline_logic(void)
{
	bool expired = false;
	const uint64_t min_us = 300ULL;
	const uint64_t max_us = 3600000000ULL;

	assert(nvmm_vlapic_lvt_timer_mode(0U << 17) == NVMM_VLAPIC_TIMER_MODE_ONESHOT);
	assert(nvmm_vlapic_lvt_timer_mode(1U << 17) == NVMM_VLAPIC_TIMER_MODE_PERIODIC);
	assert(nvmm_vlapic_lvt_timer_mode(2U << 17) == NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE);

	/* Disarmed (deadline == 0) */
	assert(nvmm_vlapic_tsc_deadline_delay_us(0ULL, 100000ULL, 2500000ULL,
	    min_us, max_us, &expired) == 0ULL);
	assert(!expired);

	/* Immediate expiry (deadline <= now_tsc) */
	assert(nvmm_vlapic_tsc_deadline_delay_us(100000ULL, 100000ULL, 2500000ULL,
	    min_us, max_us, &expired) == 0ULL);
	assert(expired);
	assert(nvmm_vlapic_tsc_deadline_delay_us(99999ULL, 100000ULL, 2500000ULL,
	    min_us, max_us, &expired) == 0ULL);
	assert(expired);

	/* Exact 1 ms at 2.5 GHz (2,500,000 kHz -> 2,500,000 ticks = 1000 us) */
	assert(nvmm_vlapic_tsc_deadline_delay_us(1000000ULL + 2500000ULL, 1000000ULL,
	    2500000ULL, min_us, max_us, &expired) == 1000ULL);
	assert(!expired);

	/* Sub-minimum delta clamped to min_us */
	assert(nvmm_vlapic_tsc_deadline_delay_us(1000000ULL + 100ULL, 1000000ULL,
	    2500000ULL, min_us, max_us, &expired) == min_us);
	assert(!expired);

	/* Huge delta clamped to max_us without uint64 overflow */
	assert(nvmm_vlapic_tsc_deadline_delay_us(UINT64_MAX, 0ULL,
	    2500000ULL, min_us, max_us, &expired) == max_us);
	assert(!expired);

	/* Zero tsc_khz safely falls back to 2 GHz */
	assert(nvmm_vlapic_tsc_deadline_delay_us(2000000ULL, 0ULL,
	    0ULL, min_us, max_us, &expired) == 1000ULL);
	assert(!expired);
}
int
main(void)
{
	test_vlapic_logic();
	test_vlapic_tsc_deadline_logic();
	test_vmx_irq_state_logic();
	test_vlapic_reset_and_msi_logic();
	printf("h_irqchip_test: all tests passed\n");
	return 0;
}
