/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 *
 * Lock hierarchy:
 *   vcpu->lock -> vioapic->lock -> mach->irq_lock -> vlapic->lock (leaf).
 *   Timer calls (cancel_timer / add_timer) are NEVER invoked while holding
 *   any spinlock.
 */

#include <errno.h>
#include <string.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_irqchip.h"
#include "nvmm_ioctl.h"

static uint32_t
nvmm_vlapic_read_reg32(const struct nvmm_vlapic *vlapic, uint32_t offset)
{
	uint32_t val; memcpy(&val, &vlapic->regs[offset], sizeof(val)); return val;
}

static void
nvmm_vlapic_write_reg32(struct nvmm_vlapic *vlapic, uint32_t offset, uint32_t val)
{
	memcpy(&vlapic->regs[offset], &val, sizeof(val));
}

static uint8_t
nvmm_vlapic_deliverable_irr_locked(struct nvmm_vlapic *vlapic)
{
	uint32_t irr[8], tpr = nvmm_vlapic_read_reg32(vlapic, VLAPIC_TPR);
	for (unsigned int i = 0; i < 8U; i++) {
		uint32_t *irr_reg = (uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16U)];
		irr[i] = __atomic_load_n(irr_reg, __ATOMIC_ACQUIRE);
	}
	return nvmm_vlapic_deliverable_vector(irr, tpr, vlapic->isr);
}

bool
nvmm_vlapic_set_irr_locked(struct nvmm_vlapic *vlapic, uint8_t vector)
{
	if (vlapic == NULL || vector < 16U ||
	    (nvmm_vlapic_read_reg32(vlapic, VLAPIC_SVR) & 0x100U) == 0U)
		return false;
	uint32_t *irr_reg = (uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + ((vector / 32U) * 16U)];
	__sync_fetch_and_or(irr_reg, (1U << (vector % 32U)));
	return true;
}

static int32
nvmm_vlapic_timer_hook(struct timer *t)
{
	struct nvmm_vlapic *vlapic = (struct nvmm_vlapic *)t->user_data;
	os_irq_state_t st;
	struct nvmm_cpu *wake_vcpu = NULL;
	int kick_hcpu = -1;
	if (vlapic == NULL || __atomic_load_n(&vlapic->dying, __ATOMIC_ACQUIRE))
		return B_HANDLED_INTERRUPT;
	os_spinlock_lock(&vlapic->lock, st);
	if (!vlapic->dying && vlapic->present && vlapic->vcpu != NULL) {
		uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		if (!vlapic->timer_periodic)
			vlapic->timer_oneshot_done = true;
		if ((lvt & (1U << 16)) == 0) {
			uint8_t vec = (uint8_t)(lvt & 0xFFU);
			if (nvmm_vlapic_set_irr_locked(vlapic, vec)) {
				wake_vcpu = vlapic->vcpu;
				kick_hcpu = __atomic_load_n(
				    &vlapic->vcpu->hcpu_last, __ATOMIC_ACQUIRE);
			}
		}
	}
	os_spinlock_unlock(&vlapic->lock, st);

	if (wake_vcpu != NULL)
		nvmm_vcpu_wake_hlt(wake_vcpu);
	if (kick_hcpu != -1)
		nvmm_vcpu_kick_hcpu(kick_hcpu);
	return B_HANDLED_INTERRUPT;
}

static void
nvmm_vlapic_timer_reprogram(struct nvmm_vlapic *vlapic, bool stop_only,
    bool reset_count, bool from_tdcr)
{
	os_irq_state_t st;
	bool should_arm = false, periodic = false;
	bigtime_t delay_us = 0;
	os_spinlock_lock(&vlapic->lock, st);
	vlapic->timer_periodic = false;
	os_spinlock_unlock(&vlapic->lock, st);
	/* Unconditionally cancel and drain any in-flight hook before re-arming. */
	cancel_timer(&vlapic->timer);
	os_spinlock_lock(&vlapic->lock, st);
	if (reset_count) {
		vlapic->count_load_time = system_time();
		vlapic->timer_oneshot_done = false;
	}
	if (!stop_only && !vlapic->dying && vlapic->tmict != 0) {
		uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		uint32_t tdcr = nvmm_vlapic_read_reg32(vlapic, VLAPIC_TDCR);
		uint32_t mode = (lvt >> 17) & 0x3U;
		uint64_t full_us = nvmm_vlapic_timer_period_us(vlapic->tmict, nvmm_vlapic_tdcr_divisor(tdcr));
		if ((lvt & (1U << 16)) == 0 && mode != 2U) {
			if (mode == 1U) {
				delay_us = (bigtime_t)full_us; periodic = true; should_arm = true;
			} else if (!vlapic->timer_oneshot_done) {
				bigtime_t now = system_time();
				uint64_t el = (now > vlapic->count_load_time) ? (uint64_t)(now - vlapic->count_load_time) : 0ULL;
				uint64_t rem = 0ULL;
				if (nvmm_vlapic_oneshot_delay_us(full_us, el, &rem)) {
					delay_us = (bigtime_t)rem; should_arm = true;
				} else if (from_tdcr) {
					delay_us = NVMM_VLAPIC_MIN_PERIOD_US; should_arm = true;
				} else
					vlapic->timer_oneshot_done = true;
			}
		}
	}
	if (should_arm) vlapic->timer_periodic = periodic;
	os_spinlock_unlock(&vlapic->lock, st);
	if (should_arm && !__atomic_load_n(&vlapic->dying, __ATOMIC_ACQUIRE)) {
		uint32 flags = periodic ? B_PERIODIC_TIMER : B_ONE_SHOT_RELATIVE_TIMER;
		vlapic->timer.user_data = vlapic;
		if (add_timer(&vlapic->timer, nvmm_vlapic_timer_hook, delay_us, flags) != B_OK) {
			os_spinlock_lock(&vlapic->lock, st);
			vlapic->timer_periodic = false;
			os_spinlock_unlock(&vlapic->lock, st);
		}
	}
}

int
nvmm_vlapic_create(struct nvmm_machine *mach, struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic = os_mem_zalloc(sizeof(*vlapic));
	os_irq_state_t irq_st;
	if (vlapic == NULL)
		return ENOMEM;
	os_spinlock_init(&vlapic->lock);
	nvmm_vlapic_init_regs(vlapic->regs, vcpu->cpuid);
	vlapic->present = true; vlapic->dying = false; vlapic->timer_periodic = false;
	vlapic->vcpu = vcpu;
	vlapic->timer.cpu = 0xffff;
	vlapic->timer.user_data = vlapic;
	os_spinlock_lock(&mach->irq_lock, irq_st);
	vcpu->vlapic = vlapic;
	os_spinlock_unlock(&mach->irq_lock, irq_st);
	return 0;
}

void
nvmm_vlapic_destroy(struct nvmm_machine *mach, struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t irq_st, lapic_st;
	if (mach == NULL || vcpu == NULL)
		return;
	os_spinlock_lock(&mach->irq_lock, irq_st);
	vlapic = vcpu->vlapic;
	vcpu->vlapic = NULL;
	if (vlapic != NULL) {
		os_spinlock_lock(&vlapic->lock, lapic_st);
		vlapic->dying = true; vlapic->present = false; vlapic->timer_periodic = false;
		os_spinlock_unlock(&vlapic->lock, lapic_st);
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);
	if (vlapic == NULL)
		return;
	__atomic_store_n(&vlapic->dying, true, __ATOMIC_RELEASE);
	cancel_timer(&vlapic->timer);
	os_spinlock_destroy(&vlapic->lock);
	os_mem_free(vlapic, sizeof(*vlapic));
}

void
nvmm_vlapic_interrupt_accepted(struct nvmm_vlapic *vlapic, uint8_t vector)
{
	os_irq_state_t st;
	if (vlapic == NULL || !vlapic->present)
		return;
	unsigned int i = vector / 32U, j = vector % 32U;
	os_spinlock_lock(&vlapic->lock, st);
	if (vlapic->present && !vlapic->dying) {
		uint32_t *irr = (uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16U)];
		uint32_t *isr = (uint32_t *)&vlapic->regs[VLAPIC_ISR_BASE + (i * 16U)];
		__sync_fetch_and_and(irr, ~(1U << j));
		vlapic->isr[i] |= (1U << j); *isr |= (1U << j);
	}
	os_spinlock_unlock(&vlapic->lock, st);
}

void
nvmm_vlapic_set_irr(struct nvmm_cpu *vcpu, uint8_t vector)
{
	os_irq_state_t irq_st;
	bool woke = false;
	int kick_hcpu = -1;
	if (vcpu == NULL || vcpu->mach == NULL || vector < 16U)
		return;
	struct nvmm_machine *mach = vcpu->mach;
	os_spinlock_lock(&mach->irq_lock, irq_st);
	if (vcpu->vlapic != NULL && vcpu->vlapic->present && !vcpu->vlapic->dying &&
	    nvmm_vlapic_set_irr_locked(vcpu->vlapic, vector)) {
		woke = true;
		kick_hcpu = __atomic_load_n(&vcpu->hcpu_last, __ATOMIC_ACQUIRE);
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	if (woke)
		nvmm_vcpu_wake_hlt(vcpu);
	if (kick_hcpu != -1)
		nvmm_vcpu_kick_hcpu(kick_hcpu);
}

bool
nvmm_vlapic_has_pending_irr(const struct nvmm_vlapic *vlapic)
{
	if (vlapic == NULL || !__atomic_load_n(&vlapic->present, __ATOMIC_ACQUIRE))
		return false;
	uint32_t irr[8], isr[8];
	bool any = false;
	for (unsigned int i = 0; i < 8U; i++) {
		const uint32_t *irr_reg = (const uint32_t *)&vlapic->regs[VLAPIC_IRR_BASE + (i * 16U)];
		irr[i] = __atomic_load_n(irr_reg, __ATOMIC_ACQUIRE);
		if (i == 0U) irr[i] &= ~0xFFFFU;
		if (irr[i] != 0U) any = true;
	}
	if (!any)
		return false;
	uint32_t tpr = __atomic_load_n((const uint32_t *)&vlapic->regs[VLAPIC_TPR], __ATOMIC_ACQUIRE);
	for (unsigned int i = 0; i < 8U; i++)
		isr[i] = __atomic_load_n(&vlapic->isr[i], __ATOMIC_ACQUIRE);
	return nvmm_vlapic_deliverable_vector(irr, tpr, isr) != 0U;
}

bool
nvmm_vlapic_has_pending_work(struct nvmm_cpu *vcpu)
{
	if (vcpu == NULL)
		return false;

	struct nvmm_vlapic *vlapic = vcpu->vlapic;
	if (nvmm_vlapic_has_pending_irr(vlapic))
		return true;

	struct nvmm_machine *mach = vcpu->mach;
	if (mach == NULL || mach->vpic == NULL || !nvmm_vpic_has_pending(mach))
		return false;

	if (vlapic == NULL || !__atomic_load_n(&vlapic->present,
	    __ATOMIC_ACQUIRE)) {
		return true;
	}

	os_irq_state_t st;
	uint32_t lint0;
	os_spinlock_lock(&vlapic->lock, st);
	lint0 = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_LINT0);
	os_spinlock_unlock(&vlapic->lock, st);

	return nvmm_vlapic_has_deliverable_work(false, true, lint0);
}

static void
nvmm_vlapic_deliver_vector(struct nvmm_machine *mach, uint32_t src_cpuid,
    uint8_t dest, uint8_t dest_mode, uint8_t shorthand, uint8_t vector,
    uint8_t delivery_mode)
{
	uint8_t wake_ids[NVMM_MAX_VCPUS];
	size_t nwakes = 0;
	int16_t kicks[NVMM_MAX_VCPUS];
	size_t nkicks = 0;
	struct nvmm_cpu *best_target = NULL;
	bool best_is_self = false;
	uint32_t best_tpr = 0x100U;
	os_irq_state_t irq_st;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	for (nvmm_cpuid_t i = 0; i < NVMM_MAX_VCPUS; i++) {
		struct nvmm_cpu *target = &mach->cpus[i];
		bool is_self = (i == src_cpuid);
		bool match = false;

		if (!target->present || target->vlapic == NULL ||
		    !target->vlapic->present || target->vlapic->dying ||
		    (nvmm_vlapic_read_reg32(target->vlapic, VLAPIC_SVR) & 0x100U) == 0U)
			continue;

		switch (shorthand) {
		case 0: match = nvmm_vioapic_dest_matches(dest, dest_mode, i); break;
		case 1: match = is_self; break;
		case 2: match = true; break;
		case 3: match = !is_self; break;
		}
		if (!match) continue;

		if (delivery_mode == 1U) {
			uint32_t tpr = nvmm_vlapic_read_reg32(target->vlapic, VLAPIC_TPR) & 0xFFU;
			if (tpr < best_tpr) {
				best_tpr = tpr; best_target = target; best_is_self = is_self;
			}
			continue;
		}

		if (nvmm_vlapic_set_irr_locked(target->vlapic, vector)) {
			wake_ids[nwakes++] = (uint8_t)i;
			if (!is_self) {
				int hcpu = __atomic_load_n(&target->hcpu_last, __ATOMIC_ACQUIRE);
				if (hcpu >= 0 && hcpu <= INT16_MAX) kicks[nkicks++] = (int16_t)hcpu;
			}
		}
		if (shorthand == 0 && dest_mode == 0U && dest != 0xFFU)
			break;
	}
	if (best_target != NULL && nvmm_vlapic_set_irr_locked(best_target->vlapic, vector)) {
		wake_ids[nwakes++] = (uint8_t)best_target->cpuid;
		if (!best_is_self) {
			int hcpu = __atomic_load_n(&best_target->hcpu_last, __ATOMIC_ACQUIRE);
			if (hcpu >= 0 && hcpu <= INT16_MAX) kicks[nkicks++] = (int16_t)hcpu;
		}
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	for (size_t w = 0; w < nwakes; w++)
		nvmm_vcpu_wake_hlt(&mach->cpus[wake_ids[w]]);
	for (size_t k = 0; k < nkicks; k++)
		nvmm_vcpu_kick_hcpu(kicks[k]);
}

int
nvmm_vlapic_msi_inject(struct nvmm_machine *mach, uint64_t addr, uint32_t data)
{
	struct nvmm_msi_decoded msi;
	bool bad_addr = false;
	if (mach == NULL) return EINVAL;
	if (!nvmm_msi_decode(addr, data, &msi, &bad_addr)) return bad_addr ? EINVAL : 0;
	nvmm_vlapic_deliver_vector(mach, UINT32_MAX, msi.dest_id, msi.dest_mode, 0,
	    msi.vector, msi.delivery_mode);
	return 0;
}

bool
nvmm_vlapic_sync_interrupts(struct nvmm_cpu *vcpu, uint8_t *vector_out,
    bool *from_vlapic_out)
{
	struct nvmm_machine *mach;

	if (vector_out != NULL)
		*vector_out = 0;
	if (from_vlapic_out != NULL)
		*from_vlapic_out = false;

	if (vcpu == NULL || vcpu->mach == NULL)
		return false;

	mach = vcpu->mach;

	struct nvmm_vlapic *vlapic = vcpu->vlapic;
	if (vlapic != NULL && vlapic->present) {
		os_irq_state_t st;
		uint8_t irr_vec;
		uint32_t lint0;

		os_spinlock_lock(&vlapic->lock, st);
		irr_vec = nvmm_vlapic_deliverable_irr_locked(vlapic);
		lint0 = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_LINT0);
		os_spinlock_unlock(&vlapic->lock, st);
		if (irr_vec != 0) {
			if (vector_out != NULL) *vector_out = irr_vec;
			if (from_vlapic_out != NULL) *from_vlapic_out = true;
			return true;
		}

		/*
		 * No vLAPIC IRR pending: check legacy ExtINT routed through
		 * LINT0 when unmasked and configured for ExtINT (mode 7).
		 */
		if (mach->vpic != NULL && nvmm_vpic_has_pending(mach)) {
			bool masked = (lint0 & (1U << 16)) != 0;
			uint8_t delmode = (uint8_t)((lint0 >> 8) & 0x7U);
			if (!masked && delmode == 7U) {
				int vec = nvmm_vpic_get_intr(mach);
				if (vec >= 0) {
					if (vector_out != NULL)
						*vector_out = (uint8_t)vec;
					if (from_vlapic_out != NULL)
						*from_vlapic_out = false;
					return true;
				}
			}
		}

		return false;
	}

	/* No vLAPIC present: fall back directly to legacy vPIC. */
	if (mach->vpic != NULL && nvmm_vpic_has_pending(mach)) {
		int vec = nvmm_vpic_get_intr(mach);
		if (vec >= 0) {
			if (vector_out != NULL)
				*vector_out = (uint8_t)vec;
			if (from_vlapic_out != NULL)
				*from_vlapic_out = false;
			return true;
		}
	}
	return false;
}

static void
nvmm_vlapic_deliver_ipi(struct nvmm_cpu *src_vcpu, uint32_t icrl, uint32_t icrh)
{
	uint8_t vector = (uint8_t)(icrl & 0xFFU);
	uint8_t delivery_mode = (uint8_t)((icrl >> 8) & 0x7U);
	uint8_t dest_mode = (uint8_t)((icrl >> 11) & 0x1U);
	uint8_t shorthand = (uint8_t)((icrl >> 18) & 0x3U);
	uint8_t dest = (uint8_t)((icrh >> 24) & 0xFFU);
	if ((delivery_mode != 0U && delivery_mode != 1U) || vector < 16U)
		return;

	nvmm_vlapic_deliver_vector(src_vcpu->mach, src_vcpu->cpuid, dest,
	    dest_mode, shorthand, vector, delivery_mode);
}

int
nvmm_vlapic_handle_mmio(struct nvmm_cpu *vcpu, gpaddr_t gpa, bool is_write,
    void *data, size_t size)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t st;
	uint64_t offset;
	uint32_t val = 0;

	if (vcpu == NULL || vcpu->vlapic == NULL || !vcpu->vlapic->present ||
	    data == NULL || gpa < VLAPIC_BASE ||
	    gpa - VLAPIC_BASE > PAGE_SIZE - 4 || size != 4 ||
	    ((gpa - VLAPIC_BASE) & 3) != 0) {
		return EINVAL;
	}

	vlapic = vcpu->vlapic;
	offset = gpa - VLAPIC_BASE;

	if (!is_write) {
		uint32_t out = 0;
		os_spinlock_lock(&vlapic->lock, st);
		if (offset == VLAPIC_PPR) {
			out = nvmm_vlapic_ppr(
			    nvmm_vlapic_read_reg32(vlapic, VLAPIC_TPR),
			    vlapic->isr);
		} else if (offset == VLAPIC_TMCCT) {
			uint32_t lvt = nvmm_vlapic_read_reg32(vlapic,
			    VLAPIC_LVT_TIMER);
			uint32_t mode = (lvt >> 17) & 0x3U;
			if (vlapic->tmict != 0 && (mode == 1U
			    || (mode == 0U && !vlapic->timer_oneshot_done))) {
				bigtime_t now = system_time();
				uint64_t elapsed_us = (now > vlapic->count_load_time)
				    ? (uint64_t)(now - vlapic->count_load_time) : 0;
				uint32_t tdcr = nvmm_vlapic_read_reg32(vlapic,
				    VLAPIC_TDCR);
				out = nvmm_vlapic_tmcct_remaining(vlapic->tmict,
				    nvmm_vlapic_tdcr_divisor(tdcr),
				    mode == 1U, elapsed_us);
			}
		} else if (offset != VLAPIC_EOI) {
			out = nvmm_vlapic_read_reg32(vlapic, (uint32_t)offset);
		}
		os_spinlock_unlock(&vlapic->lock, st);
		memcpy(data, &out, sizeof(out));
		return 0;
	}

	memcpy(&val, data, sizeof(val));

	switch (offset) {
	case VLAPIC_TPR:
		os_spinlock_lock(&vlapic->lock, st);
		nvmm_vlapic_write_reg32(vlapic, VLAPIC_TPR, val & 0xFFU);
		os_spinlock_unlock(&vlapic->lock, st);
		break;

	case VLAPIC_EOI:
	{
		bool have_eoi = false;
		uint8_t eoi_vec = 0;

		os_spinlock_lock(&vlapic->lock, st);
		uint8_t vec = nvmm_vlapic_find_highest_vector(vlapic->isr, false);
		if (vec != 0 || (vlapic->isr[0] & 1U) != 0) {
			unsigned int i = vec / 32U, j = vec % 32U;
			vlapic->isr[i] &= ~(1U << j);
			*(uint32_t *)&vlapic->regs[VLAPIC_ISR_BASE + (i * 16U)] &= ~(1U << j);
			eoi_vec = vec;
			have_eoi = true;
		}
		os_spinlock_unlock(&vlapic->lock, st);

		if (have_eoi)
			nvmm_vioapic_eoi(vcpu->mach, vcpu, eoi_vec);
		break;
	}
	case VLAPIC_ICRL:
	{
		/* VLAPIC_ICRH falls through to the generic default handler. */
		uint32_t icrl_stored = val & ~(1U << 12);
		os_spinlock_lock(&vlapic->lock, st);
		nvmm_vlapic_write_reg32(vlapic, VLAPIC_ICRL, icrl_stored);
		uint32_t icrh = nvmm_vlapic_read_reg32(vlapic, VLAPIC_ICRH);
		os_spinlock_unlock(&vlapic->lock, st);
		nvmm_vlapic_deliver_ipi(vcpu, icrl_stored, icrh);
		break;
	}

	case VLAPIC_LVT_TIMER:
	{
		bool stop_timer = false, start_timer = false, mode_changed = false;
		os_spinlock_lock(&vlapic->lock, st);
		uint32_t old_lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		nvmm_vlapic_write_reg32(vlapic, VLAPIC_LVT_TIMER, val);
		mode_changed = ((old_lvt ^ val) & (3U << 17)) != 0;
		if (mode_changed) vlapic->timer_oneshot_done = false;
		if ((val & (1U << 16)) != 0)
			stop_timer = true;
		else if (vlapic->tmict != 0 && (((val >> 17) & 0x3U) == 1U || !vlapic->timer_oneshot_done)
		    && (((old_lvt ^ val) & ((1U << 16) | (3U << 17))) != 0))
			start_timer = true;
		os_spinlock_unlock(&vlapic->lock, st);
		if (stop_timer || start_timer)
			nvmm_vlapic_timer_reprogram(vlapic, stop_timer,
			    mode_changed || (start_timer && (((val >> 17) & 0x3U) == 1U)),
			    false);
		break;
	}
	case VLAPIC_TMICT:
		os_spinlock_lock(&vlapic->lock, st);
		nvmm_vlapic_write_reg32(vlapic, VLAPIC_TMICT, val);
		vlapic->tmict = val; vlapic->timer_oneshot_done = false;
		os_spinlock_unlock(&vlapic->lock, st);
		nvmm_vlapic_timer_reprogram(vlapic, val == 0, true, false);
		break;
	case VLAPIC_TDCR:
	{
		bool reprogram = false;
		bool periodic_mode = false;
		os_spinlock_lock(&vlapic->lock, st);
		uint32_t old_div = nvmm_vlapic_tdcr_divisor(
		    nvmm_vlapic_read_reg32(vlapic, VLAPIC_TDCR));
		uint32_t new_div = nvmm_vlapic_tdcr_divisor(val);
		nvmm_vlapic_write_reg32(vlapic, VLAPIC_TDCR, val);
		if (old_div != new_div && vlapic->tmict != 0) {
			uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
			uint32_t mode = (lvt >> 17) & 0x3U;
			periodic_mode = (mode == 1U);
			if (periodic_mode || (mode == 0U && !vlapic->timer_oneshot_done)) {
				bool masked = (lvt & (1U << 16)) != 0;
				if (mode == 0U) {
					bigtime_t now = system_time();
					uint64_t el = (now > vlapic->count_load_time)
					    ? (uint64_t)(now - vlapic->count_load_time) : 0ULL;
					int64_t load = 0;
					if (!nvmm_vlapic_rebased_load_time(el, old_div, new_div,
					        vlapic->tmict, false, (int64_t)now, &load) && masked)
						vlapic->timer_oneshot_done = true;
					vlapic->count_load_time = (bigtime_t)load;
				}
				reprogram = !masked;
			}
		}
		os_spinlock_unlock(&vlapic->lock, st);
		if (reprogram)
			nvmm_vlapic_timer_reprogram(vlapic, false, periodic_mode, true);
		break;
	}

	default:
		if (nvmm_vlapic_reg_is_readonly((uint32_t)offset))
			break;
		os_spinlock_lock(&vlapic->lock, st);
		nvmm_vlapic_write_reg32(vlapic, (uint32_t)offset, val);
		os_spinlock_unlock(&vlapic->lock, st);
		break;
	}

	return 0;
}

int
nvmm_vlapic_ioctl(struct nvmm_cpu *vcpu, unsigned long cmd, void *data)
{
	struct nvmm_ioc_lapic_ctrl *args = data;
	if (cmd != NVMM_IOC_LAPIC_CTRL || args == NULL || vcpu == NULL ||
	    vcpu->vlapic == NULL || !vcpu->vlapic->present ||
	    args->reg >= VLAPIC_SIZE || (args->reg & 3) != 0)
		return EINVAL;
	uint32_t val = args->write ? (uint32_t)args->val : 0;
	int error = nvmm_vlapic_handle_mmio(vcpu, VLAPIC_BASE + args->reg,
	    args->write, &val, sizeof(val));
	if (!args->write && error == 0)
		args->val = val;
	return error;
}
