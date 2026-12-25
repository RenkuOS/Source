/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2022 The Haiku Project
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

#ifndef __HAIKU__
#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/systm.h>
#endif

#include <errno.h>
#include <string.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_irqchip.h"
#include "nvmm_ioctl.h"

/* Floor host LAPIC timer period at 10 us to prevent guest timer storms. */
#define NVMM_VLAPIC_MIN_PERIOD_US	10

/* Cap single TSC-deadline relative timer at 1 hour (in us) to avoid overflow. */
#define NVMM_VLAPIC_MAX_DEADLINE_US	3600000000ULL

static uint64_t g_nvmm_host_tsc_khz = 0;

static inline uint64_t
nvmm_vlapic_rdtsc(void)
{
	uint32_t low, high;
	__asm __volatile("rdtsc" : "=a" (low), "=d" (high));
	return ((uint64_t)high << 32) | (uint64_t)low;
}

static uint64_t
nvmm_vlapic_host_tsc_khz(void)
{
	uint64_t khz = __atomic_load_n(&g_nvmm_host_tsc_khz, __ATOMIC_ACQUIRE);
	if (khz != 0)
		return khz;

	/* Calibrate once over ~2 ms against Haiku's calibrated system_time(). */
	bigtime_t t0 = system_time();
	uint64_t c0 = nvmm_vlapic_rdtsc();
	spin(2000);
	uint64_t c1 = nvmm_vlapic_rdtsc();
	bigtime_t t1 = system_time();

	if (t1 > t0 && c1 > c0) {
		uint64_t dt_us = (uint64_t)(t1 - t0);
		uint64_t dc = c1 - c0;
		/* kHz = (dc * 1000) / dt_us */
		khz = (dc / dt_us) * 1000ULL + ((dc % dt_us) * 1000ULL) / dt_us;
	}
	if (khz < 500000ULL || khz > 10000000ULL)
		khz = 2000000ULL;

	__atomic_store_n(&g_nvmm_host_tsc_khz, khz, __ATOMIC_RELEASE);
	return khz;
}
static uint32_t
nvmm_vlapic_read_reg32(const struct nvmm_vlapic *vlapic, uint32_t offset)
{
	uint32_t val;
	memcpy(&val, &vlapic->regs[offset], sizeof(val));
	return val;
}

static void
nvmm_vlapic_write_reg32(struct nvmm_vlapic *vlapic, uint32_t offset,
    uint32_t val)
{
	memcpy(&vlapic->regs[offset], &val, sizeof(val));
}

static uint8_t
nvmm_vlapic_find_highest_irr_locked(struct nvmm_vlapic *vlapic)
{
	uint32_t irr[8];

	for (unsigned int i = 0; i < 8U; i++) {
		uint32_t *irr_reg = (uint32_t *)&vlapic->regs[
		    VLAPIC_IRR_BASE + (i * 16U)];
		irr[i] = __atomic_load_n(irr_reg, __ATOMIC_ACQUIRE);
	}

	return nvmm_vlapic_find_highest_vector(irr, true);
}

void
nvmm_vlapic_set_irr_locked(struct nvmm_vlapic *vlapic, uint8_t vector)
{
	if (vlapic == NULL || vector < 16U)
		return;

	unsigned int i = vector / 32U;
	unsigned int j = vector % 32U;
	uint32_t *irr_reg = (uint32_t *)&vlapic->regs[
	    VLAPIC_IRR_BASE + (i * 16U)];

	__sync_fetch_and_or(irr_reg, (1U << j));
}

static int32
nvmm_vlapic_timer_hook(struct timer *t)
{
	struct nvmm_vlapic *vlapic = (struct nvmm_vlapic *)t->user_data;
	os_irq_state_t st;
	int kick_hcpu = -1;

	if (vlapic == NULL || __atomic_load_n(&vlapic->dying, __ATOMIC_ACQUIRE))
		return B_HANDLED_INTERRUPT;

	os_spinlock_lock(&vlapic->lock, st);
	if (!vlapic->dying && vlapic->present && vlapic->vcpu != NULL) {
		uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		uint32_t mode = nvmm_vlapic_lvt_timer_mode(lvt);
		if (mode != NVMM_VLAPIC_TIMER_MODE_PERIODIC) {
			vlapic->timer_armed = false;
			vlapic->timer_gen++;
		}
		if (mode == NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE)
			vlapic->tsc_deadline = 0ULL;
		if ((lvt & (1U << 16)) == 0) {
			uint8_t vec = (uint8_t)(lvt & 0xFFU);
			if (vec >= 16U) {
				nvmm_vlapic_set_irr_locked(vlapic, vec);
				kick_hcpu = __atomic_load_n(
				    &vlapic->vcpu->hcpu_last, __ATOMIC_ACQUIRE);
			}
		}
	}
	os_spinlock_unlock(&vlapic->lock, st);

	if (kick_hcpu != -1)
		nvmm_vcpu_kick_hcpu(kick_hcpu);

	return B_HANDLED_INTERRUPT;
}

static void
nvmm_vlapic_timer_reprogram(struct nvmm_vlapic *vlapic, bool stop_only)
{
	os_irq_state_t st;
	bool was_armed = false;
	bool should_arm = false;
	bool periodic = false;
	bigtime_t period_us = 0;
	uint64_t gen;

	os_spinlock_lock(&vlapic->lock, st);
	was_armed = vlapic->timer_armed;
	vlapic->timer_armed = false;
	gen = ++vlapic->timer_gen;

	if (!stop_only && !vlapic->dying && vlapic->tmict != 0) {
		uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		uint32_t tdcr = nvmm_vlapic_read_reg32(vlapic, VLAPIC_TDCR);
		uint32_t divisor = nvmm_vlapic_tdcr_divisor(tdcr);
		uint32_t mode = (lvt >> 17) & 0x3U;

		/*
		 * 1 GHz virtual APIC bus clock:
		 * period_us = (tmict * divisor) / 1000.
		 */
		uint64_t period_ns = (uint64_t)vlapic->tmict * (uint64_t)divisor;
		period_us = (bigtime_t)(period_ns / 1000ULL);
		if (period_us < NVMM_VLAPIC_MIN_PERIOD_US)
			period_us = NVMM_VLAPIC_MIN_PERIOD_US;

		vlapic->count_load_time = system_time();

		/* Do not arm host timer while LVT timer is masked or TSC-deadline. */
		if ((lvt & (1U << 16)) == 0 && mode != 2U) {
			should_arm = true;
			periodic = (mode == 1U);
		}
	}
	os_spinlock_unlock(&vlapic->lock, st);

	if (was_armed)
		cancel_timer(&vlapic->timer);

	if (should_arm && !__atomic_load_n(&vlapic->dying, __ATOMIC_ACQUIRE)) {
		uint32 flags = periodic ? B_PERIODIC_TIMER
		    : B_ONE_SHOT_RELATIVE_TIMER;
		vlapic->timer.user_data = vlapic;
		if (add_timer(&vlapic->timer, nvmm_vlapic_timer_hook,
		    period_us, flags) == B_OK) {
			os_spinlock_lock(&vlapic->lock, st);
			if (!vlapic->dying && vlapic->timer_gen == gen)
				vlapic->timer_armed = true;
			os_spinlock_unlock(&vlapic->lock, st);
		}
	}
}

int
nvmm_vlapic_create(struct nvmm_machine *mach, struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t irq_st;

	vlapic = os_mem_zalloc(sizeof(*vlapic));
	if (vlapic == NULL)
		return ENOMEM;

	os_spinlock_init(&vlapic->lock);
	nvmm_vlapic_init_regs(vlapic->regs, vcpu->cpuid);
	vlapic->present = true;
	vlapic->dying = false;
	vlapic->timer_armed = false;
	vlapic->vcpu = vcpu;
	vlapic->timer.user_data = vlapic;

	/* Pre-calibrate host TSC frequency outside any VMEXIT hot path. */
	(void)nvmm_vlapic_host_tsc_khz();

	os_spinlock_lock(&mach->irq_lock, irq_st);
	vcpu->vlapic = vlapic;
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	return 0;
}

void
nvmm_vlapic_destroy(struct nvmm_machine *mach, struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t irq_st;
	os_irq_state_t lapic_st;
	bool armed = false;

	if (mach == NULL || vcpu == NULL)
		return;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	vlapic = vcpu->vlapic;
	vcpu->vlapic = NULL;
	if (vlapic != NULL) {
		os_spinlock_lock(&vlapic->lock, lapic_st);
		vlapic->dying = true;
		vlapic->present = false;
		armed = vlapic->timer_armed;
		vlapic->timer_armed = false;
		vlapic->timer_gen++;
		os_spinlock_unlock(&vlapic->lock, lapic_st);
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	if (vlapic == NULL)
		return;

	__atomic_store_n(&vlapic->dying, true, __ATOMIC_RELEASE);

	if (armed)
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

	unsigned int i = vector / 32U;
	unsigned int j = vector % 32U;

	os_spinlock_lock(&vlapic->lock, st);
	if (vlapic->present && !vlapic->dying) {
		uint32_t *irr_reg = (uint32_t *)&vlapic->regs[
		    VLAPIC_IRR_BASE + (i * 16U)];
		uint32_t *isr_reg = (uint32_t *)&vlapic->regs[
		    VLAPIC_ISR_BASE + (i * 16U)];

		__sync_fetch_and_and(irr_reg, ~(1U << j));
		vlapic->isr[i] |= (1U << j);
		*isr_reg |= (1U << j);
	}
	os_spinlock_unlock(&vlapic->lock, st);
}

void
nvmm_vlapic_set_irr(struct nvmm_cpu *vcpu, uint8_t vector)
{
	struct nvmm_machine *mach;
	os_irq_state_t irq_st;
	int kick_hcpu = -1;

	if (vcpu == NULL || vcpu->mach == NULL || vector < 16U)
		return;

	mach = vcpu->mach;
	os_spinlock_lock(&mach->irq_lock, irq_st);
	if (vcpu->vlapic != NULL && vcpu->vlapic->present &&
	    !vcpu->vlapic->dying) {
		nvmm_vlapic_set_irr_locked(vcpu->vlapic, vector);
		kick_hcpu = __atomic_load_n(&vcpu->hcpu_last, __ATOMIC_ACQUIRE);
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	if (kick_hcpu != -1)
		nvmm_vcpu_kick_hcpu(kick_hcpu);
}

bool
nvmm_vlapic_has_pending_irr(const struct nvmm_vlapic *vlapic)
{
	if (vlapic == NULL || !__atomic_load_n(&vlapic->present,
	    __ATOMIC_ACQUIRE)) {
		return false;
	}

	for (unsigned int i = 0; i < 8U; i++) {
		const uint32_t *irr_reg = (const uint32_t *)&vlapic->regs[
		    VLAPIC_IRR_BASE + (i * 16U)];
		uint32_t bits = __atomic_load_n(irr_reg, __ATOMIC_ACQUIRE);
		if (i == 0U)
			bits &= ~0xFFFFU;
		if (bits != 0U)
			return true;
	}

	return false;
}

int
nvmm_vlapic_msi_inject(struct nvmm_machine *mach, uint64_t addr, uint32_t data)
{
	struct nvmm_msi_decoded msi;
	bool bad_addr = false;
	int16_t kicks[NVMM_MAX_VCPUS];
	size_t nkicks = 0;
	os_irq_state_t irq_st;

	if (mach == NULL)
		return EINVAL;

	if (!nvmm_msi_decode(addr, data, &msi, &bad_addr))
		return bad_addr ? EINVAL : 0;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	for (nvmm_cpuid_t i = 0; i < NVMM_MAX_VCPUS; i++) {
		struct nvmm_cpu *target = &mach->cpus[i];

		if (!target->present || target->vlapic == NULL ||
		    !target->vlapic->present || target->vlapic->dying) {
			continue;
		}

		if (!nvmm_vioapic_dest_matches(msi.dest_id, msi.dest_mode, i))
			continue;

		nvmm_vlapic_set_irr_locked(target->vlapic, msi.vector);

		int hcpu = __atomic_load_n(&target->hcpu_last,
		    __ATOMIC_ACQUIRE);
		if (hcpu >= 0 && hcpu <= INT16_MAX)
			kicks[nkicks++] = (int16_t)hcpu;

		if (msi.dest_mode == 0U && msi.dest_id != 0xFFU)
			break;
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	for (size_t k = 0; k < nkicks; k++)
		nvmm_vcpu_kick_hcpu(kicks[k]);

	return 0;
}

bool
nvmm_vlapic_sync_interrupts(struct nvmm_cpu *vcpu, uint8_t *vector_out,
    bool *from_vlapic_out)
{
	struct nvmm_vlapic *vlapic;

	if (vector_out != NULL)
		*vector_out = 0;
	if (from_vlapic_out != NULL)
		*from_vlapic_out = false;

	if (vcpu == NULL || vcpu->mach == NULL)
		return false;

	vlapic = vcpu->vlapic;

	if (vlapic != NULL && vlapic->present) {
		os_irq_state_t st;
		uint8_t irr_vec;

		os_spinlock_lock(&vlapic->lock, st);
		irr_vec = nvmm_vlapic_find_highest_irr_locked(vlapic);
		os_spinlock_unlock(&vlapic->lock, st);

		if (irr_vec != 0) {
			if (vector_out != NULL)
				*vector_out = irr_vec;
			if (from_vlapic_out != NULL)
				*from_vlapic_out = true;
			return true;
		}
	}

	return false;
}

static void
nvmm_vlapic_deliver_ipi(struct nvmm_cpu *src_vcpu, uint32_t icrl, uint32_t icrh)
{
	struct nvmm_machine *mach = src_vcpu->mach;
	uint8_t vector = (uint8_t)(icrl & 0xFFU);
	uint8_t delivery_mode = (uint8_t)((icrl >> 8) & 0x7U);
	uint8_t dest_mode = (uint8_t)((icrl >> 11) & 0x1U);
	uint8_t shorthand = (uint8_t)((icrl >> 18) & 0x3U);
	uint8_t dest = (uint8_t)((icrh >> 24) & 0xFFU);
	int16_t kicks[NVMM_MAX_VCPUS];
	size_t nkicks = 0;
	os_irq_state_t irq_st;

	/* Fast path for Fixed (0) and Lowest Priority (1) IPIs. */
	if ((delivery_mode != 0U && delivery_mode != 1U) || vector < 16U)
		return;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	for (nvmm_cpuid_t i = 0; i < NVMM_MAX_VCPUS; i++) {
		struct nvmm_cpu *target = &mach->cpus[i];
		bool is_self = (i == src_vcpu->cpuid);
		bool match = false;

		if (!target->present || target->vlapic == NULL ||
		    !target->vlapic->present || target->vlapic->dying) {
			continue;
		}

		switch (shorthand) {
		case 0:
			match = nvmm_vioapic_dest_matches(dest, dest_mode, i);
			break;
		case 1:
			match = is_self;
			break;
		case 2:
			match = true;
			break;
		case 3:
			match = !is_self;
			break;
		}

		if (match) {
			nvmm_vlapic_set_irr_locked(target->vlapic, vector);
			if (!is_self) {
				int hcpu = __atomic_load_n(&target->hcpu_last,
				    __ATOMIC_ACQUIRE);
				if (hcpu >= 0 && hcpu <= INT16_MAX)
					kicks[nkicks++] = (int16_t)hcpu;
			}
		}
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	for (size_t k = 0; k < nkicks; k++)
		nvmm_vcpu_kick_hcpu(kicks[k]);
}

int
nvmm_vlapic_handle_mmio(struct nvmm_cpu *vcpu, gpaddr_t gpa, bool is_write,
    void *data, size_t size)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t st;
	uint64_t offset;
	uint32_t val = 0;
	uint32_t out = 0;

	if (vcpu == NULL || vcpu->vlapic == NULL || !vcpu->vlapic->present ||
	    data == NULL) {
		return EINVAL;
	}

	if (gpa < VLAPIC_BASE || gpa - VLAPIC_BASE > PAGE_SIZE - 4 ||
	    size != 4 || ((gpa - VLAPIC_BASE) & 3) != 0) {
		return EINVAL;
	}

	vlapic = vcpu->vlapic;
	offset = gpa - VLAPIC_BASE;

	if (is_write)
		memcpy(&val, data, sizeof(val));

	switch (offset) {
	case VLAPIC_ID:
	case VLAPIC_VER:
		if (!is_write) {
			os_spinlock_lock(&vlapic->lock, st);
			out = nvmm_vlapic_read_reg32(vlapic, (uint32_t)offset);
			os_spinlock_unlock(&vlapic->lock, st);
			memcpy(data, &out, sizeof(out));
		}
		break;

	case VLAPIC_TPR:
		os_spinlock_lock(&vlapic->lock, st);
		if (is_write) {
			nvmm_vlapic_write_reg32(vlapic, VLAPIC_TPR, val & 0xFFU);
		} else {
			out = nvmm_vlapic_read_reg32(vlapic, VLAPIC_TPR) & 0xFFU;
		}
		os_spinlock_unlock(&vlapic->lock, st);
		if (!is_write)
			memcpy(data, &out, sizeof(out));
		break;

	case VLAPIC_EOI:
		if (is_write) {
			bool have_eoi = false;
			uint8_t eoi_vec = 0;

			os_spinlock_lock(&vlapic->lock, st);
			uint8_t vec = nvmm_vlapic_find_highest_vector(
			    vlapic->isr, false);
			if (vec != 0 || (vlapic->isr[0] & 1U) != 0) {
				unsigned int i = vec / 32U;
				unsigned int j = vec % 32U;
				vlapic->isr[i] &= ~(1U << j);
				uint32_t *isr_reg = (uint32_t *)&vlapic->regs[
				    VLAPIC_ISR_BASE + (i * 16U)];
				*isr_reg &= ~(1U << j);
				eoi_vec = vec;
				have_eoi = true;
			}
			os_spinlock_unlock(&vlapic->lock, st);
			(void)eoi_vec;
			(void)have_eoi;
		}
		break;

	case VLAPIC_ICRL:
		if (is_write) {
			uint32_t icrh;
			/* Delivery Status (bit 12) is read-only and always idle (0). */
			uint32_t icrl_stored = val & ~(1U << 12);

			os_spinlock_lock(&vlapic->lock, st);
			nvmm_vlapic_write_reg32(vlapic, VLAPIC_ICRL, icrl_stored);
			icrh = nvmm_vlapic_read_reg32(vlapic, VLAPIC_ICRH);
			os_spinlock_unlock(&vlapic->lock, st);

			nvmm_vlapic_deliver_ipi(vcpu, icrl_stored, icrh);
		} else {
			os_spinlock_lock(&vlapic->lock, st);
			out = nvmm_vlapic_read_reg32(vlapic, VLAPIC_ICRL);
			os_spinlock_unlock(&vlapic->lock, st);
			memcpy(data, &out, sizeof(out));
		}
		break;

	case VLAPIC_LVT_TIMER:
		if (is_write) {
			bool stop_timer = false;
			bool start_timer = false;

			os_spinlock_lock(&vlapic->lock, st);
			uint32_t old_lvt = nvmm_vlapic_read_reg32(vlapic,
			    VLAPIC_LVT_TIMER);
			nvmm_vlapic_write_reg32(vlapic, VLAPIC_LVT_TIMER, val);
			uint32_t new_mode = nvmm_vlapic_lvt_timer_mode(val);
			bool mode_changed = ((old_lvt ^ val) & (3U << 17)) != 0;
			if (mode_changed) {
				/* SDM: changing timer mode disarms and clears IA32_TSC_DEADLINE. */
				vlapic->tsc_deadline = 0ULL;
				stop_timer = true;
			}
			if ((val & (1U << 16)) != 0) {
				stop_timer = true;
			} else if (new_mode != NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE &&
			    ((old_lvt ^ val) & ((1U << 16) | (3U << 17))) != 0) {
				start_timer = true;
			}
			os_spinlock_unlock(&vlapic->lock, st);

			if (stop_timer)
				nvmm_vlapic_timer_reprogram(vlapic, true);
			else if (start_timer)
				nvmm_vlapic_timer_reprogram(vlapic, false);
		} else {
			os_spinlock_lock(&vlapic->lock, st);
			out = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
			os_spinlock_unlock(&vlapic->lock, st);
			memcpy(data, &out, sizeof(out));
		}
		break;

	case VLAPIC_TMICT:
		if (is_write) {
			os_spinlock_lock(&vlapic->lock, st);
			nvmm_vlapic_write_reg32(vlapic, VLAPIC_TMICT, val);
			vlapic->tmict = val;
			os_spinlock_unlock(&vlapic->lock, st);

			nvmm_vlapic_timer_reprogram(vlapic, val == 0);
		} else {
			os_spinlock_lock(&vlapic->lock, st);
			out = nvmm_vlapic_read_reg32(vlapic, VLAPIC_TMICT);
			os_spinlock_unlock(&vlapic->lock, st);
			memcpy(data, &out, sizeof(out));
		}
		break;

	case VLAPIC_TMCCT:
		if (!is_write) {
			os_spinlock_lock(&vlapic->lock, st);
			uint32_t lvt = nvmm_vlapic_read_reg32(vlapic,
			    VLAPIC_LVT_TIMER);
			if (vlapic->tmict == 0 ||
			    nvmm_vlapic_lvt_timer_mode(lvt) == NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE) {
				out = 0;
			} else {
				bigtime_t now = system_time();
				uint64_t elapsed_us = (now > vlapic->count_load_time)
				    ? (uint64_t)(now - vlapic->count_load_time)
				    : 0;
				uint32_t tdcr = nvmm_vlapic_read_reg32(vlapic,
				    VLAPIC_TDCR);
				uint32_t divisor = nvmm_vlapic_tdcr_divisor(tdcr);
				bool periodic = (nvmm_vlapic_lvt_timer_mode(lvt) ==
				    NVMM_VLAPIC_TIMER_MODE_PERIODIC);
				out = nvmm_vlapic_tmcct_remaining(vlapic->tmict,
				    divisor, periodic, elapsed_us);
			}
			os_spinlock_unlock(&vlapic->lock, st);
			memcpy(data, &out, sizeof(out));
		}
		break;

	default:
		os_spinlock_lock(&vlapic->lock, st);
		if (is_write) {
			nvmm_vlapic_write_reg32(vlapic, (uint32_t)offset, val);
		} else {
			out = nvmm_vlapic_read_reg32(vlapic, (uint32_t)offset);
		}
		os_spinlock_unlock(&vlapic->lock, st);
		if (!is_write)
			memcpy(data, &out, sizeof(out));
		break;
	}

	return 0;
}

uint64_t
nvmm_vlapic_rdmsr_tsc_deadline(struct nvmm_cpu *vcpu)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t st;
	uint64_t val = 0ULL;

	if (vcpu == NULL)
		return 0ULL;
	vlapic = vcpu->vlapic;
	if (vlapic == NULL || !vlapic->present)
		return 0ULL;

	os_spinlock_lock(&vlapic->lock, st);
	if (!vlapic->dying && vlapic->present) {
		uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
		if (nvmm_vlapic_lvt_timer_mode(lvt) ==
		    NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE) {
			val = vlapic->tsc_deadline;
		}
	}
	os_spinlock_unlock(&vlapic->lock, st);

	return val;
}

void
nvmm_vlapic_wrmsr_tsc_deadline(struct nvmm_cpu *vcpu, uint64_t val,
    uint64_t now_guest_tsc)
{
	struct nvmm_vlapic *vlapic;
	os_irq_state_t st;
	bool was_armed = false;
	bool should_arm = false;
	uint64_t delay_us = 0ULL;
	uint64_t gen;

	if (vcpu == NULL)
		return;
	vlapic = vcpu->vlapic;
	if (vlapic == NULL || !vlapic->present)
		return;

	uint64_t tsc_khz = nvmm_vlapic_host_tsc_khz();

	os_spinlock_lock(&vlapic->lock, st);
	if (vlapic->dying || !vlapic->present) {
		os_spinlock_unlock(&vlapic->lock, st);
		return;
	}
	uint32_t lvt = nvmm_vlapic_read_reg32(vlapic, VLAPIC_LVT_TIMER);
	if (nvmm_vlapic_lvt_timer_mode(lvt) !=
	    NVMM_VLAPIC_TIMER_MODE_TSCDEADLINE) {
		os_spinlock_unlock(&vlapic->lock, st);
		return;
	}

	was_armed = vlapic->timer_armed;
	vlapic->timer_armed = false;
	gen = ++vlapic->timer_gen;

	bool expired_now = false;
	delay_us = nvmm_vlapic_tsc_deadline_delay_us(val, now_guest_tsc,
	    tsc_khz, NVMM_VLAPIC_MIN_PERIOD_US, NVMM_VLAPIC_MAX_DEADLINE_US,
	    &expired_now);

	if (val == 0ULL) {
		vlapic->tsc_deadline = 0ULL;
	} else if (expired_now) {
		vlapic->tsc_deadline = 0ULL;
		if ((lvt & (1U << 16)) == 0) {
			uint8_t vec = (uint8_t)(lvt & 0xFFU);
			if (vec >= 16U)
				nvmm_vlapic_set_irr_locked(vlapic, vec);
		}
	} else {
		vlapic->tsc_deadline = val;
		should_arm = true;
	}
	os_spinlock_unlock(&vlapic->lock, st);

	if (was_armed)
		cancel_timer(&vlapic->timer);

	if (should_arm && !__atomic_load_n(&vlapic->dying, __ATOMIC_ACQUIRE)) {
		vlapic->timer.user_data = vlapic;
		if (add_timer(&vlapic->timer, nvmm_vlapic_timer_hook,
		    (bigtime_t)delay_us, B_ONE_SHOT_RELATIVE_TIMER) == B_OK) {
			os_spinlock_lock(&vlapic->lock, st);
			if (!vlapic->dying && vlapic->timer_gen == gen)
				vlapic->timer_armed = true;
			os_spinlock_unlock(&vlapic->lock, st);
		}
	}
}

int
nvmm_vlapic_ioctl(struct nvmm_cpu *vcpu, unsigned long cmd, void *data)
{
	struct nvmm_ioc_lapic_ctrl *args = data;

	if (cmd != NVMM_IOC_LAPIC_CTRL || args == NULL)
		return EINVAL;

	if (vcpu == NULL || vcpu->vlapic == NULL || !vcpu->vlapic->present)
		return EINVAL;

	if (args->reg > PAGE_SIZE - 4 || (args->reg & 3) != 0)
		return EINVAL;

	if (args->write) {
		uint32_t val = (uint32_t)args->val;
		return nvmm_vlapic_handle_mmio(vcpu, VLAPIC_BASE + args->reg,
		    true, &val, sizeof(val));
	}

	uint32_t val = 0;
	int error = nvmm_vlapic_handle_mmio(vcpu, VLAPIC_BASE + args->reg,
	    false, &val, sizeof(val));
	if (error == 0)
		args->val = val;
	return error;
}
