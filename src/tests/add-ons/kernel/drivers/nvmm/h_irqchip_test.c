/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Host-runnable unit tests for NVMM vLAPIC and MSI pure logic.
 * Build & run with:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -Isrc/add-ons/kernel/drivers/nvmm \
 *       src/tests/add-ons/kernel/drivers/nvmm/h_irqchip_test.c \
 *       -o /tmp/h_irqchip_test && /tmp/h_irqchip_test
 */

#undef NDEBUG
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
test_vioapic_logic(void)
{
	/* Destination matching: physical, logical flat, broadcast */
	assert(nvmm_vioapic_dest_matches(0, 0, 0));
	assert(!nvmm_vioapic_dest_matches(1, 0, 0));
	assert(nvmm_vioapic_dest_matches(3, 0, 3));
	assert(nvmm_vioapic_dest_matches(0x05, 1, 0));
	assert(!nvmm_vioapic_dest_matches(0x05, 1, 1));
	assert(nvmm_vioapic_dest_matches(0x05, 1, 2));
	assert(!nvmm_vioapic_dest_matches(0x01, 1, 8));
	assert(nvmm_vioapic_dest_matches(0xFF, 1, 0));
	assert(nvmm_vioapic_dest_matches(0xFF, 1, 15));

	/* RTE lower-32 write preserves upper 32 bits and Remote-IRR */
	uint64_t rte = ((uint64_t)0x02 << 56) | NVMM_VIOAPIC_RTE_REMOTE_IRR
	    | NVMM_VIOAPIC_RTE_TRIGMODE | NVMM_VIOAPIC_RTE_MASK | 0x30U;
	bool inject = false;
	rte = nvmm_vioapic_rte_write_lo(rte,
	    (uint32_t)(NVMM_VIOAPIC_RTE_TRIGMODE | 0x31U), true, &inject);
	/* Remote-IRR was already set, so must remain set and NOT double-inject */
	assert((rte >> 56) == 0x02);
	assert((rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0);
	assert((rte & 0xFFU) == 0x31U);
	assert(!inject);

	/* Unmasking level-triggered RTE with pin asserted & Remote-IRR clear injects */
	rte = ((uint64_t)0x01 << 56) | NVMM_VIOAPIC_RTE_TRIGMODE
	    | NVMM_VIOAPIC_RTE_MASK | 0x40U;
	rte = nvmm_vioapic_rte_write_lo(rte,
	    (uint32_t)(NVMM_VIOAPIC_RTE_TRIGMODE | 0x40U), true, &inject);
	assert(inject);
	assert((rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0);

	/* Edge-triggered: only 0 -> 1 rising edge triggers */
	uint32_t irr = 0;
	rte = 0x22U; /* unmasked, edge, vector 0x22 */
	assert(nvmm_vioapic_set_irq_eval(&rte, &irr, 2, true));
	assert((irr & (1U << 2)) != 0);
	assert(!nvmm_vioapic_set_irq_eval(&rte, &irr, 2, true)); /* already high */
	assert(!nvmm_vioapic_set_irq_eval(&rte, &irr, 2, false));
	assert((irr & (1U << 2)) == 0);
	assert(nvmm_vioapic_set_irq_eval(&rte, &irr, 2, true)); /* rising again */

	/* Invalid vector < 16 must not inject */
	rte = 0x05U;
	irr = 0;
	assert(!nvmm_vioapic_set_irq_eval(&rte, &irr, 1, true));

	/* Level-triggered + EOI re-injection */
	irr = 0;
	rte = NVMM_VIOAPIC_RTE_TRIGMODE | 0x50U;
	assert(nvmm_vioapic_set_irq_eval(&rte, &irr, 5, true));
	assert((rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0);
	assert(!nvmm_vioapic_set_irq_eval(&rte, &irr, 5, true));
	/* EOI while pin still high -> clears and immediately re-triggers */
	assert(nvmm_vioapic_eoi_eval(&rte, irr, 5, 0x50U));
	assert((rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0);
	/* Deassert pin, then EOI -> clears Remote-IRR and does not re-trigger */
	assert(!nvmm_vioapic_set_irq_eval(&rte, &irr, 5, false));
	assert(!nvmm_vioapic_eoi_eval(&rte, irr, 5, 0x50U));
	assert((rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) == 0);
}


static void
test_vlapic_logic(void)
{
	/* TDCR divisor decoding */
	static const struct { uint32_t val, div; } tdcr[] = {
		{0x0, 2}, {0x1, 4}, {0x2, 8}, {0x3, 16},
		{0x8, 32}, {0x9, 64}, {0xA, 128}, {0xB, 1}
	};
	for (size_t i = 0; i < sizeof(tdcr) / sizeof(tdcr[0]); i++)
		assert(nvmm_vlapic_tdcr_divisor(tdcr[i].val) == tdcr[i].div);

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
test_vpit_logic(void)
{
	/* Overflow-safe tick conversion across >5 hours and >1 year */
	assert(nvmm_vpit_elapsed_ticks(0) == 0);
	assert(nvmm_vpit_elapsed_ticks(1000000000ULL) == NVMM_VPIT_FREQ_HZ);
	/* 5 hours = 18000s (previously overflowed uint64_t at ~4.28h) */
	uint64_t five_hours_ns = 18000ULL * 1000000000ULL;
	assert(nvmm_vpit_elapsed_ticks(five_hours_ns)
	    == 18000ULL * NVMM_VPIT_FREQ_HZ);
	/* 1 year = 31536000s */
	uint64_t one_year_ns = 31536000ULL * 1000000000ULL;
	assert(nvmm_vpit_elapsed_ticks(one_year_ns)
	    == 31536000ULL * NVMM_VPIT_FREQ_HZ);

	/* Clean-room 8254 PIT state machine + port 0x61 channel 2 calibration */
	assert(nvmm_pit_owns_port(0x40) && nvmm_pit_owns_port(0x43) &&
	    nvmm_pit_owns_port(0x61));
	assert(!nvmm_pit_owns_port(0x20) && !nvmm_pit_owns_port(0x3F8));

	struct nvmm_pit_core pit;
	nvmm_pit_core_init(&pit);

	/* Program channel 0: LSB/MSB, mode 2, reload 11932 (~10 ms) */
	bool arm = false, periodic = false;
	uint64_t period_ns = 0;
	nvmm_pit_core_write(&pit, 0x43, 0x34, 1000000ULL, &arm, &periodic, &period_ns);
	assert(!arm);
	nvmm_pit_core_write(&pit, 0x40, 11932 & 0xFF, 1000000ULL, &arm, &periodic, &period_ns);
	assert(!arm);
	nvmm_pit_core_write(&pit, 0x40, (11932 >> 8) & 0xFF, 1000000ULL,
	    &arm, &periodic, &period_ns);
	assert(arm && periodic);
	assert(period_ns >= 9900000ULL && period_ns <= 10100000ULL);

	/* Latch and read channel 0 halfway through (~5 ms later) */
	nvmm_pit_core_write(&pit, 0x43, 0x00, 6000000ULL, &arm, &periodic, &period_ns);
	uint8_t lo = nvmm_pit_core_read(&pit, 0x40, 6000000ULL);
	uint8_t hi = nvmm_pit_core_read(&pit, 0x40, 6000000ULL);
	uint16_t latched = (uint16_t)(lo | ((uint16_t)hi << 8));
	assert(latched > 5800 && latched < 6100);

	/* Program channel 1 with known value, then write port 0x61:
	 * channel 1 MUST NOT be corrupted by port 0x61 writes! */
	nvmm_pit_core_write(&pit, 0x43, 0x70, 1000000ULL, &arm, &periodic, &period_ns);
	nvmm_pit_core_write(&pit, 0x41, 0x34, 1000000ULL, &arm, &periodic, &period_ns);
	nvmm_pit_core_write(&pit, 0x41, 0x12, 1000000ULL, &arm, &periodic, &period_ns);

	/* Port 0x61: enable channel 2 gate (bit 0) and program ch2 mode 0 = 1193 (~1 ms) */
	nvmm_pit_core_write(&pit, 0x61, 0x01, 1000000ULL, &arm, &periodic, &period_ns);
	assert(!arm);
	assert(pit.ch[1].reload == 0x1234); /* channel 1 untouched! */

	nvmm_pit_core_write(&pit, 0x43, 0xB0, 1000000ULL, &arm, &periodic, &period_ns);
	nvmm_pit_core_write(&pit, 0x42, 1193 & 0xFF, 1000000ULL, &arm, &periodic, &period_ns);
	nvmm_pit_core_write(&pit, 0x42, (1193 >> 8) & 0xFF, 1000000ULL,
	    &arm, &periodic, &period_ns);
	/* Before 1 ms elapses, port 0x61 bit 5 (ch2 OUT) is 0 */
	assert((nvmm_pit_core_read(&pit, 0x61, 1500000ULL) & 0x20U) == 0);
	/* After 1.5 ms elapses, port 0x61 bit 5 (ch2 OUT) is 1 */
	assert((nvmm_pit_core_read(&pit, 0x61, 2500000ULL) & 0x20U) != 0);
}



static void
test_vpic_logic(void)
{
	assert(nvmm_pic_owns_port(0x20) && nvmm_pic_owns_port(0xA1) &&
	    nvmm_pic_owns_port(0x4D0) && nvmm_pic_owns_port(0x4D1));
	assert(!nvmm_pic_owns_port(0x40) && !nvmm_pic_owns_port(0x3F8));

	struct nvmm_pic_core pic;
	nvmm_pic_core_init(&pic);
	assert(pic.chip[0].imr == 0xFFU && pic.chip[1].imr == 0xFFU);

	/* Initialize master (base 0x20, cascade on IRQ2) and slave (base 0x28) */
	nvmm_pic_core_write(&pic, 0x20, 0x11); /* ICW1: edge, cascade, ICW4 */
	nvmm_pic_core_write(&pic, 0x21, 0x20); /* ICW2: base 0x20 */
	nvmm_pic_core_write(&pic, 0x21, 0x04); /* ICW3: slave on IRQ2 */
	nvmm_pic_core_write(&pic, 0x21, 0x01); /* ICW4: 8086 mode */
	nvmm_pic_core_write(&pic, 0x21, 0x00); /* OCW1: unmask all */

	nvmm_pic_core_write(&pic, 0xA0, 0x11);
	nvmm_pic_core_write(&pic, 0xA1, 0x28); /* ICW2: base 0x28 */
	nvmm_pic_core_write(&pic, 0xA1, 0x02); /* ICW3: cascade id 2 */
	nvmm_pic_core_write(&pic, 0xA1, 0x01); /* ICW4: 8086 mode */
	nvmm_pic_core_write(&pic, 0xA1, 0x00); /* OCW1: unmask all */

	/* Edge IRQ 0 on master: rising edge sets IRR, repeated high does not re-set */
	assert(nvmm_pic_core_set_irq(&pic, 0, true));
	assert(pic.irq_pending);
	int vec = nvmm_pic_core_ack(&pic);
	assert(vec == 0x20);
	assert((pic.chip[0].isr & 0x01U) != 0);
	/* Line is still high -> second set_irq(0, true) must NOT re-trigger edge */
	assert(!nvmm_pic_core_set_irq(&pic, 0, true));
	assert((pic.chip[0].irr & 0x01U) == 0);
	/* Non-specific EOI clears ISR bit 0 */
	nvmm_pic_core_write(&pic, 0x20, 0x20);
	assert(pic.chip[0].isr == 0);

	/* Slave cascade: IRQ 12 -> vector 0x28 + 4 = 0x2C */
	assert(nvmm_pic_core_set_irq(&pic, 12, true));
	assert(pic.irq_pending);
	vec = nvmm_pic_core_ack(&pic);
	assert(vec == 0x2C);
	assert((pic.chip[0].isr & (1U << 2)) != 0);
	assert((pic.chip[1].isr & (1U << 4)) != 0);
	/* EOI slave and master */
	nvmm_pic_core_write(&pic, 0xA0, 0x20);
	nvmm_pic_core_write(&pic, 0x20, 0x20);
	assert(pic.chip[0].isr == 0 && pic.chip[1].isr == 0);

	/* Level-triggered via ELCR (IRQ 11 on slave, bit 3) */
	nvmm_pic_core_write(&pic, 0x4D1, (1U << 3));
	assert(nvmm_pic_core_read(&pic, 0x4D1) == (1U << 3));
	assert(nvmm_pic_core_set_irq(&pic, 11, true));
	assert(nvmm_pic_core_ack(&pic) == 0x2B);
	/* Still asserted: after EOI, IRQ 11 must remain pending */
	nvmm_pic_core_write(&pic, 0xA0, 0x20);
	nvmm_pic_core_write(&pic, 0x20, 0x20);
	assert(pic.irq_pending);
	assert(nvmm_pic_core_ack(&pic) == 0x2B);
	nvmm_pic_core_set_irq(&pic, 11, false);
	nvmm_pic_core_write(&pic, 0xA0, 0x20);
	nvmm_pic_core_write(&pic, 0x20, 0x20);
	assert(!pic.irq_pending);

	/* Auto-EOI mode clears ISR automatically on INTACK */
	nvmm_pic_core_write(&pic, 0x20, 0x11);
	nvmm_pic_core_write(&pic, 0x21, 0x20);
	nvmm_pic_core_write(&pic, 0x21, 0x04);
	nvmm_pic_core_write(&pic, 0x21, 0x03); /* Auto-EOI */
	nvmm_pic_core_write(&pic, 0x21, 0x00);
	nvmm_pic_core_set_irq(&pic, 1, true);
	assert(nvmm_pic_core_ack(&pic) == 0x21);
	assert(pic.chip[0].isr == 0);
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

	/* PPR and TPR/ISR priority masking */
	uint32_t irr[8], isr[8];
	memset(irr, 0, sizeof(irr));
	memset(isr, 0, sizeof(isr));
	irr[0x31 / 32U] |= (1U << (0x31 % 32U));
	assert(nvmm_vlapic_deliverable_vector(irr, 0x00U, isr) == 0x31U);
	assert(nvmm_vlapic_deliverable_vector(irr, 0x30U, isr) == 0U);
	isr[0xEC / 32U] |= (1U << (0xEC % 32U));
	assert(nvmm_vlapic_ppr(0x00U, isr) == 0xE0U);
	assert(nvmm_vlapic_deliverable_vector(irr, 0x00U, isr) == 0U);
	irr[0xF0 / 32U] |= (1U << (0xF0 % 32U));
	assert(nvmm_vlapic_deliverable_vector(irr, 0x00U, isr) == 0xF0U);

	/* Delivery mode filtering: only Fixed (0) and Lowest Priority (1) deliverable */
	for (uint32_t dm = 0; dm < 8U; dm++) {
		uint32_t data = (dm << 8) | 0x60U;
		bool ok = nvmm_msi_decode(0xFEE00000ULL, data, &msi, &bad_addr);
		assert(!bad_addr);
		assert(ok == (dm == 0U || dm == 1U));
	}
}


static void
test_vlapic_security_hardening(void)
{
	/* SEC-19: host LAPIC timer period floor (>= 250 us; set to 300 us) */
	assert(NVMM_VLAPIC_MIN_PERIOD_US >= 250U);
	assert(nvmm_vlapic_timer_period_us(0U, 1U) == NVMM_VLAPIC_MIN_PERIOD_US);
	assert(nvmm_vlapic_timer_period_us(1U, 1U) == NVMM_VLAPIC_MIN_PERIOD_US);
	assert(nvmm_vlapic_timer_period_us(299999U, 1U) == NVMM_VLAPIC_MIN_PERIOD_US);
	assert(nvmm_vlapic_timer_period_us(300000U, 1U) == 300ULL);
	assert(nvmm_vlapic_timer_period_us(1000000U, 16U) == 16000ULL);
	assert(nvmm_vlapic_timer_period_us(1000000U, 0U) == 1000ULL);
	uint64_t rem = 0ULL;
	assert(nvmm_vlapic_oneshot_delay_us(10000ULL, 8000ULL, &rem) && rem == 2000ULL);
	assert(nvmm_vlapic_oneshot_delay_us(10000ULL, 9950ULL, &rem) && rem == NVMM_VLAPIC_MIN_PERIOD_US);
	assert(!nvmm_vlapic_oneshot_delay_us(10000ULL, 20000ULL, &rem) && rem == 0ULL);

	/* Rebase TDCR mid-countdown: 1M ticks at div 16, switch to div 1 after 8ms keeps 500k ticks */
	int64_t rebased = 0;
	assert(nvmm_vlapic_rebased_load_time(8000ULL, 16U, 1U, 1000000U, false, 50000, &rebased));
	assert(rebased == 50000 - 500);
	assert(nvmm_vlapic_oneshot_delay_us(nvmm_vlapic_timer_period_us(1000000U, 1U),
	    (uint64_t)(50000 - rebased), &rem) && rem == 500ULL);
	/* 1 tick left at div 16 -> div 1 clamps < 1ms elapsed so interrupt still fires */
	assert(nvmm_vlapic_rebased_load_time(15999ULL, 16U, 1U, 1000000U, false, 50000, &rebased));
	assert(nvmm_vlapic_oneshot_delay_us(1000ULL, (uint64_t)(50000 - rebased), &rem)
	    && rem == NVMM_VLAPIC_MIN_PERIOD_US);
	assert(!nvmm_vlapic_rebased_load_time(16000ULL, 16U, 1U, 1000000U, false, 50000, &rebased));
	/* Expired 100us@div1 at 150us -> div128: keeps elapsed >= full_new_us and TMCCT == 0 */
	assert(!nvmm_vlapic_rebased_load_time(150ULL, 1U, 128U, 100000U, false, 50000, &rebased));
	assert(rebased == 50000 - 12800);
	assert(nvmm_vlapic_tmcct_remaining(100000U, 128U, false, (uint64_t)(50000 - rebased)) == 0U);
	assert(!nvmm_vlapic_oneshot_delay_us(nvmm_vlapic_timer_period_us(100000U, 128U),
	    (uint64_t)(50000 - rebased), &rem));

	/* SEC-57: architectural read-only APIC registers & OOB offsets blocked */
	static const uint32_t ro[] = {
		0x0020U, 0x0030U, 0x0090U, 0x00A0U, 0x00C0U, 0x0390U, 0x0400U, 0x0FFCU
	};
	for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); i++)
		assert(nvmm_vlapic_reg_is_readonly(ro[i]));
	for (uint32_t off = 0x0100U; off < 0x0280U; off += 4U)
		assert(nvmm_vlapic_reg_is_readonly(off));

	/* Writable APIC registers remain permitted */
	static const uint32_t rw[] = {
		0x0080U, 0x00B0U, 0x00D0U, 0x00E0U, 0x00F0U, 0x0280U, 0x0300U, 0x0310U,
		0x0320U, 0x0330U, 0x0340U, 0x0350U, 0x0360U, 0x0370U, 0x0380U, 0x03E0U
	};
	for (size_t i = 0; i < sizeof(rw) / sizeof(rw[0]); i++)
		assert(!nvmm_vlapic_reg_is_readonly(rw[i]));
}


static void
test_vlapic_ppr_masked_irr_no_livelock(void)
{
	uint32_t irr[8] = {0};
	uint32_t isr[8] = {0};

	/* Timer vector 0xec in-service (PPR class 0xe0); lower MSI 0x30 in IRR */
	isr[0xec / 32] = 1U << (0xec % 32);
	irr[0x30 / 32] = 1U << (0x30 % 32);
	assert(nvmm_vlapic_deliverable_vector(irr, 0, isr) == 0U);

	/* Same-class vector 0xef in IRR is still masked by 0xec in ISR */
	irr[0xef / 32] |= 1U << (0xef % 32);
	assert(nvmm_vlapic_deliverable_vector(irr, 0, isr) == 0U);

	/* Higher-class IPI 0xfd in IRR preempts 0xec in ISR */
	irr[0xfd / 32] |= 1U << (0xfd % 32);
	assert(nvmm_vlapic_deliverable_vector(irr, 0, isr) == 0xfdU);

	/* After EOI clears 0xec and 0xfd is cleared, 0x30 becomes deliverable */
	irr[0xfd / 32] &= ~(1U << (0xfd % 32));
	irr[0xef / 32] &= ~(1U << (0xef % 32));
	isr[0xec / 32] = 0;
	assert(nvmm_vlapic_deliverable_vector(irr, 0, isr) == 0x30U);

	/* TPR class 0x30 masks 0x30 in IRR */
	assert(nvmm_vlapic_deliverable_vector(irr, 0x30U, isr) == 0U);
}


static void
test_inkernel_hlt_wait_logic(void)
{
	/* Only park in-kernel when IF=1 AND in-kernel vLAPIC is present. */
	assert(nvmm_hlt_should_park_inkernel(true, true));
	assert(!nvmm_hlt_should_park_inkernel(false, true));  /* cli; hlt -> userland shutdown */
	assert(!nvmm_hlt_should_park_inkernel(true, false));  /* no vLAPIC -> userland HLT */
	assert(!nvmm_hlt_should_park_inkernel(false, false));

	/* Deliverable work: vLAPIC IRR always wakes. */
	assert(nvmm_vlapic_has_deliverable_work(true, false, NVMM_VLAPIC_LVT_MASKED));
	assert(!nvmm_vlapic_has_deliverable_work(false, false, 7U << 8));

	/* vPIC pending only wakes when LINT0 is unmasked AND ExtINT (mode 7). */
	assert(nvmm_vlapic_has_deliverable_work(false, true, 7U << 8));
	assert(!nvmm_vlapic_has_deliverable_work(false, true,
	    NVMM_VLAPIC_LVT_MASKED | (7U << 8)));
	assert(!nvmm_vlapic_has_deliverable_work(false, true, 0U)); /* Fixed mode, not ExtINT */
}


int
main(void)
{
	test_vioapic_logic();
	test_vlapic_logic();
	test_vpit_logic();
	test_vpic_logic();
	test_vmx_irq_state_logic();
	test_vlapic_reset_and_msi_logic();
	test_vlapic_security_hardening();
	test_vlapic_ppr_masked_irr_no_livelock();
	test_inkernel_hlt_wait_logic();
	printf("h_irqchip_test: all tests passed\n");
	return 0;
}
