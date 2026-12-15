/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure architectural state-machine logic for NVMM in-kernel IRQCHIP
 * components and VMX/SVM interrupt delivery checks.
 *
 * This header has zero kernel dependencies so it can be compiled and
 * tested directly on the host with sanitizers enabled.
 */

#ifndef _NVMM_IRQCHIP_LOGIC_H_
#define _NVMM_IRQCHIP_LOGIC_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * vIOAPIC pure logic
 * ========================================================================= */

/*
 * Match an IOAPIC / MSI / IPI destination against a target vLAPIC.
 *
 * Physical mode (dest_mode == 0): exact match on APIC ID, or 0xFF broadcast.
 * Logical mode (dest_mode != 0): assumes flat destination model (DFR = all
 * ones) with guest LDR programmed as (1U << apic_id) for APIC IDs 0..7 (the
 * layout Linux uses in flat mode). Guests that program a custom LDR or use
 * cluster mode are not modeled here and would need LDR/DFR passed in.
 */

#define NVMM_VIOAPIC_RTE_VECTOR_MASK	0x00000000000000FFULL
#define NVMM_VIOAPIC_RTE_DELMODE_SHIFT	8
#define NVMM_VIOAPIC_RTE_DELMODE_MASK	0x0000000000000700ULL
#define NVMM_VIOAPIC_RTE_DESTMODE	(1ULL << 11)
#define NVMM_VIOAPIC_RTE_DELIVS		(1ULL << 12)
#define NVMM_VIOAPIC_RTE_POLARITY	(1ULL << 13)
#define NVMM_VIOAPIC_RTE_REMOTE_IRR	(1ULL << 14)
#define NVMM_VIOAPIC_RTE_TRIGMODE	(1ULL << 15)
#define NVMM_VIOAPIC_RTE_MASK		(1ULL << 16)
#define NVMM_VIOAPIC_RTE_DEST_SHIFT	56
static inline bool
nvmm_vioapic_dest_matches(uint8_t dest, uint8_t dest_mode, uint32_t apic_id)
{
	if (dest_mode == 0) {
		/* Physical destination mode (0xFF = broadcast) */
		return (dest == 0xFFU) || (apic_id == (uint32_t)dest);
	}

	/* Logical flat destination mode (0xFF = broadcast) */
	if (dest == 0xFFU)
		return true;
	if (apic_id >= 8U)
		return false;
	return ((uint32_t)dest & (1U << apic_id)) != 0;
}

static inline bool
nvmm_vioapic_rte_delmode_supported(uint64_t rte)
{
	uint64_t delmode = (rte & NVMM_VIOAPIC_RTE_DELMODE_MASK)
	    >> NVMM_VIOAPIC_RTE_DELMODE_SHIFT;
	/* Only Fixed (0) and Lowest Priority (1) deliver vectors via IRR/EOI */
	return delmode == 0ULL || delmode == 1ULL;
}

static inline uint64_t
nvmm_vioapic_rte_write_lo(uint64_t old_rte, uint32_t new_lo,
    bool pin_asserted, bool *should_inject)
{
	const uint64_t ro_mask = NVMM_VIOAPIC_RTE_DELIVS |
	    NVMM_VIOAPIC_RTE_REMOTE_IRR;
	uint64_t rte = (old_rte & 0xFFFFFFFF00000000ULL) |
	    ((uint64_t)new_lo & ~ro_mask) | (old_rte & ro_mask);

	if ((rte & NVMM_VIOAPIC_RTE_TRIGMODE) == 0) {
		/* Edge-triggered pins never hold Remote-IRR */
		rte &= ~NVMM_VIOAPIC_RTE_REMOTE_IRR;
	}

	bool inject = false;
	if ((rte & NVMM_VIOAPIC_RTE_TRIGMODE) != 0 &&
	    (rte & NVMM_VIOAPIC_RTE_MASK) == 0 &&
	    (rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) == 0 &&
	    nvmm_vioapic_rte_delmode_supported(rte) &&
	    pin_asserted) {
		uint8_t vec = (uint8_t)(rte & NVMM_VIOAPIC_RTE_VECTOR_MASK);
		if (vec >= 16U) {
			rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
			inject = true;
		}
	}

	if (should_inject != NULL)
		*should_inject = inject;
	return rte;
}

static inline bool
nvmm_vioapic_set_irq_eval(uint64_t *rte, uint32_t *irr_mask,
    uint8_t pin, bool level_high)
{
	if (pin >= 32U)
		return false;

	uint32_t bit = 1U << pin;
	bool prev_high = (*irr_mask & bit) != 0;

	if (level_high)
		*irr_mask |= bit;
	else
		*irr_mask &= ~bit;

	if (!level_high)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_MASK) != 0)
		return false;

	if (!nvmm_vioapic_rte_delmode_supported(*rte))
		return false;

	uint8_t vec = (uint8_t)(*rte & NVMM_VIOAPIC_RTE_VECTOR_MASK);
	if (vec < 16U)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_TRIGMODE) != 0) {
		/* Level-triggered: inject once until EOI clears Remote-IRR */
		if ((*rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) != 0)
			return false;
		*rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
		return true;
	}

	/* Edge-triggered: inject only on 0 -> 1 rising edge */
	return !prev_high;
}

static inline bool
nvmm_vioapic_eoi_eval(uint64_t *rte, uint32_t irr_mask,
    uint8_t pin, uint8_t vector)
{
	if (pin >= 32U)
		return false;

	if ((*rte & NVMM_VIOAPIC_RTE_TRIGMODE) == 0)
		return false;
	if ((uint8_t)(*rte & NVMM_VIOAPIC_RTE_VECTOR_MASK) != vector)
		return false;
	if ((*rte & NVMM_VIOAPIC_RTE_REMOTE_IRR) == 0)
		return false;

	*rte &= ~NVMM_VIOAPIC_RTE_REMOTE_IRR;

	if ((irr_mask & (1U << pin)) != 0 &&
	    (*rte & NVMM_VIOAPIC_RTE_MASK) == 0 &&
	    vector >= 16U) {
		*rte |= NVMM_VIOAPIC_RTE_REMOTE_IRR;
		return true;
	}

	return false;
}

/* =========================================================================
 * vLAPIC & MSI pure logic
 * ========================================================================= */

#define NVMM_VLAPIC_REG_ID		0x0020U
#define NVMM_VLAPIC_REG_VER		0x0030U
#define NVMM_VLAPIC_REG_DFR		0x00E0U
#define NVMM_VLAPIC_REG_SVR		0x00F0U
#define NVMM_VLAPIC_REG_LVT_TIMER	0x0320U
#define NVMM_VLAPIC_REG_LVT_THERM	0x0330U
#define NVMM_VLAPIC_REG_LVT_PERF	0x0340U
#define NVMM_VLAPIC_REG_LVT_LINT0	0x0350U
#define NVMM_VLAPIC_REG_LVT_LINT1	0x0360U
#define NVMM_VLAPIC_REG_LVT_ERROR	0x0370U

/* Floor host LAPIC timer period at 300 us (~3.3 kHz) to prevent timer storms. */
#define NVMM_VLAPIC_MIN_PERIOD_US	300U

#define NVMM_VLAPIC_VER_RESET		0x00050014U
#define NVMM_VLAPIC_DFR_RESET		0xFFFFFFFFU
#define NVMM_VLAPIC_SVR_RESET		0x000000FFU
#define NVMM_VLAPIC_LVT_MASKED		(1U << 16)

static inline void
nvmm_vlapic_init_regs(uint8_t regs[4096], uint32_t cpuid)
{
	uint32_t id = (cpuid & 0xFFU) << 24;
	uint32_t ver = NVMM_VLAPIC_VER_RESET;
	uint32_t dfr = NVMM_VLAPIC_DFR_RESET;
	uint32_t svr = NVMM_VLAPIC_SVR_RESET;
	uint32_t masked = NVMM_VLAPIC_LVT_MASKED;

	memcpy(&regs[NVMM_VLAPIC_REG_ID], &id, sizeof(id));
	memcpy(&regs[NVMM_VLAPIC_REG_VER], &ver, sizeof(ver));
	memcpy(&regs[NVMM_VLAPIC_REG_DFR], &dfr, sizeof(dfr));
	memcpy(&regs[NVMM_VLAPIC_REG_SVR], &svr, sizeof(svr));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_TIMER], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_THERM], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_PERF], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_LINT0], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_LINT1], &masked, sizeof(masked));
	memcpy(&regs[NVMM_VLAPIC_REG_LVT_ERROR], &masked, sizeof(masked));
}

#define NVMM_MSI_ADDR_PREFIX_MASK	0xFFFFFFFFFFF00000ULL
#define NVMM_MSI_ADDR_PREFIX_VAL	0x00000000FEE00000ULL

struct nvmm_msi_decoded {
	uint8_t dest_id;
	uint8_t dest_mode;
	uint8_t vector;
	uint8_t delivery_mode;
};

/*
 * Validate and decode an x86 MSI message (addr, data).
 * Returns true if the address matches the x86 LAPIC MSI window (0xFEE00000)
 * and the message is a deliverable Fixed (0) or Lowest Priority (1) interrupt
 * with vector >= 16.
 *
 * Sets *bad_addr = true when the MSI address prefix is invalid.
 */
static inline bool
nvmm_msi_decode(uint64_t addr, uint32_t data,
    struct nvmm_msi_decoded *out, bool *bad_addr)
{
	if (bad_addr != NULL)
		*bad_addr = false;

	if ((addr & NVMM_MSI_ADDR_PREFIX_MASK) != NVMM_MSI_ADDR_PREFIX_VAL) {
		if (bad_addr != NULL)
			*bad_addr = true;
		return false;
	}

	uint8_t dest_id = (uint8_t)((addr >> 12) & 0xFFU);
	uint8_t dest_mode = (uint8_t)((addr >> 2) & 0x1U);
	uint8_t vector = (uint8_t)(data & 0xFFU);
	uint8_t delivery_mode = (uint8_t)((data >> 8) & 0x7U);

	if (out != NULL) {
		out->dest_id = dest_id;
		out->dest_mode = dest_mode;
		out->vector = vector;
		out->delivery_mode = delivery_mode;
	}

	if (delivery_mode != 0U && delivery_mode != 1U)
		return false;

	if (vector < 16U)
		return false;

	return true;
}

static inline uint32_t
nvmm_vlapic_tdcr_divisor(uint32_t tdcr)
{
	uint32_t code = ((tdcr & 0x8U) >> 1) | (tdcr & 0x3U);
	return (code == 7U) ? 1U : (2U << code);
}

/*
 * Return the highest set vector in an 8x32-bit APIC IRR/ISR bitmap, or 0 when
 * no qualifying vector is set (0 is the "none" sentinel: valid deliverable x86
 * interrupt vectors are >= 16, so callers should treat 0 as absent).
 */
static inline uint8_t
nvmm_vlapic_find_highest_vector(const uint32_t words[8], bool skip_below_16)
{
	for (int i = 7; i >= 0; i--) {
		uint32_t word = words[i];
		if (word == 0)
			continue;
		for (int j = 31; j >= 0; j--) {
			if ((word & (1U << (unsigned int)j)) != 0) {
				uint8_t vec = (uint8_t)((unsigned int)i * 32U +
				    (unsigned int)j);
				if (skip_below_16 && vec < 16U)
					return 0;
				return vec;
			}
		}
	}
	return 0;
}

/* Processor Priority Register (Intel SDM Vol 3 10.8.3.1). */
static inline uint32_t
nvmm_vlapic_ppr(uint32_t tpr, const uint32_t isr[8])
{
	uint8_t isrv = nvmm_vlapic_find_highest_vector(isr, false);
	uint8_t tpr_cls = (uint8_t)(tpr & 0xF0U);
	uint8_t isr_cls = (uint8_t)(isrv & 0xF0U);
	return (tpr_cls >= isr_cls) ? (tpr & 0xFFU) : (uint32_t)isr_cls;
}

/* Highest IRR vector deliverable above PPR, or 0 if masked by TPR/ISR. */
static inline uint8_t
nvmm_vlapic_deliverable_vector(const uint32_t irr[8], uint32_t tpr,
    const uint32_t isr[8])
{
	uint8_t vec = nvmm_vlapic_find_highest_vector(irr, true);
	if (vec == 0U)
		return 0;
	uint32_t ppr = nvmm_vlapic_ppr(tpr, isr);
	return ((vec & 0xF0U) > (ppr & 0xF0U)) ? vec : 0;
}

static inline uint32_t
nvmm_vlapic_tmcct_remaining(uint32_t tmict, uint32_t divisor,
    bool periodic, uint64_t elapsed_us)
{
	if (tmict == 0)
		return 0;

	uint64_t div = (divisor == 0U) ? 1U : (uint64_t)divisor;
	uint64_t q = elapsed_us / div;
	uint64_t r = elapsed_us % div;

	if (!periodic) {
		/* 1 GHz virtual bus clock -> 1000 ticks per microsecond */
		if (q > ((uint64_t)tmict / 1000ULL) + 1ULL)
			return 0;
		uint64_t ticks = q * 1000ULL + (r * 1000ULL) / div;
		if (ticks >= (uint64_t)tmict)
			return 0;
		return (uint32_t)((uint64_t)tmict - ticks);
	}

	/*
	 * Overflow-free periodic modulo:
	 * ticks = q * 1000 + (r * 1000) / div
	 * Both terms are reduced modulo tmict (<= UINT32_MAX).
	 */
	uint64_t rem_q = ((q % tmict) * (1000ULL % tmict)) % tmict;
	uint64_t rem_r = ((r * 1000ULL) / div) % tmict;
	uint64_t mod_ticks = (rem_q + rem_r) % tmict;
	return (uint32_t)((uint64_t)tmict - mod_ticks);
}

/* True if an xAPIC register offset is read-only or beyond 0x3FF. */
static inline bool
nvmm_vlapic_reg_is_readonly(uint32_t offset)
{
	if (offset == NVMM_VLAPIC_REG_ID || offset == NVMM_VLAPIC_REG_VER
	    || offset == 0x0090U /* APR */ || offset == 0x00A0U /* PPR */
	    || offset == 0x00C0U /* RRD */ || offset == 0x0390U /* TMCCT */) {
		return true;
	}
	/* ISR (0x100..0x17F), TMR (0x180..0x1FF), IRR (0x200..0x27F) */
	if (offset >= 0x0100U && offset < 0x0280U)
		return true;
	return offset >= 0x0400U;
}

/* Clamped host timer period (us) for a 1 GHz APIC bus clock. */
static inline uint64_t
nvmm_vlapic_timer_period_us(uint32_t tmict, uint32_t divisor)
{
	uint64_t div = (divisor == 0U) ? 1U : (uint64_t)divisor;
	uint64_t period_us = ((uint64_t)tmict * div) / 1000ULL;
	return (period_us < NVMM_VLAPIC_MIN_PERIOD_US)
	    ? NVMM_VLAPIC_MIN_PERIOD_US : period_us;
}

/* Remaining one-shot delay (us) after elapsed_us; returns false if expired. */
static inline bool
nvmm_vlapic_oneshot_delay_us(uint64_t full_us, uint64_t elapsed_us,
    uint64_t *delay_out)
{
	if (elapsed_us >= full_us) {
		*delay_out = 0ULL;
		return false;
	}
	uint64_t rem = full_us - elapsed_us;
	*delay_out = (rem < NVMM_VLAPIC_MIN_PERIOD_US)
	    ? NVMM_VLAPIC_MIN_PERIOD_US : rem;
	return true;
}

/* Rebase count_load_time across TDCR divisor changes while preserving ticks. */
static inline bool
nvmm_vlapic_rebased_load_time(uint64_t elapsed_us, uint32_t old_div,
    uint32_t new_div, uint32_t tmict, bool periodic, int64_t now,
    int64_t *load_out)
{
	uint64_t od = (old_div == 0U) ? 1U : (uint64_t)old_div;
	uint64_t nd = (new_div == 0U) ? 1U : (uint64_t)new_div;
	uint64_t elapsed_ticks = (elapsed_us * 1000ULL) / od;
	uint64_t full_new_us = nvmm_vlapic_timer_period_us(tmict, (uint32_t)nd);
	if (!periodic && elapsed_ticks >= (uint64_t)tmict) {
		uint64_t expired_us = ((uint64_t)tmict * nd + 999ULL) / 1000ULL;
		if (expired_us < full_new_us)
			expired_us = full_new_us;
		*load_out = now - (int64_t)expired_us;
		return false;
	}
	if (periodic && tmict != 0U)
		elapsed_ticks %= (uint64_t)tmict;
	uint64_t new_elapsed_us = (elapsed_ticks * nd) / 1000ULL;
	if (!periodic && new_elapsed_us >= full_new_us)
		new_elapsed_us = full_new_us - 1ULL;
	*load_out = now - (int64_t)new_elapsed_us;
	return true;
}

/* =========================================================================
 * VMX / SVM interrupt delivery & HLT wakeup pure logic
 * ========================================================================= */

static inline bool
nvmm_vmx_can_deliver_deferred_irq(bool evt_pending, bool intr_deferred,
    bool can_inject_ext_int)
{
	return !evt_pending && intr_deferred && can_inject_ext_int;
}

static inline bool
nvmm_vmx_should_accept_vlapic_irq(bool intr_pending, bool intr_from_vlapic,
    bool idt_vectoring_valid)
{
	return intr_pending && intr_from_vlapic && !idt_vectoring_valid;
}

/*
 * Determine whether a guest HLT exit should immediately resume the in-kernel
 * run loop to deliver a pending interrupt instead of parking in userland.
 */
static inline bool
nvmm_hlt_should_resume(bool rflags_if, bool pending_deferred_or_virq,
    bool vlapic_irr_pending)
{
	return rflags_if && (pending_deferred_or_virq || vlapic_irr_pending);
}

#endif /* _NVMM_IRQCHIP_LOGIC_H_ */
